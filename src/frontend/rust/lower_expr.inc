static Value conditional(Lower *l, const RsExpr *e, Type t);
static Value match_expr(Lower *l, const RsExpr *e, Type t);
static bool skip_closure_template(const RsModule *mod, size_t i);
static void lvalue_addr(Lower *l, const RsExpr *e, Wire *out_addr,
                        unsigned *out_off, Type *out_type);
static Value call_fn_value(Lower *l, int fid, Type ret, Wire *argv, unsigned n);
static Wire static_global_addr(Lower *l, unsigned ci) {
    return node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                l->static_offs[ci] - 1);
}
static bool const_is_storage_static(Lower *l, unsigned ci) {
    return l->static_offs && ci < l->mod->const_count && l->static_offs[ci];
}

/* Element count of a storage static's initializer array, following
 * borrows and const references. */
static size_t static_array_len(Lower *l, unsigned ci) {
    if (ci >= l->mod->const_count) return 0;
    const RsExpr *arr = l->mod->consts[ci].value;
    unsigned seen[16];
    int nseen = 0;
    for (int depth = 0; depth < 16 && arr; depth++) {
        if (arr->kind == RS_EXPR_BORROW) {
            arr = arr->u.borrow.expr;
            continue;
        }
        if (arr->kind == RS_EXPR_VAR && arr->constant) {
            unsigned nci = arr->constant - 1;
            bool dup = false;
            for (int si = 0; si < nseen; si++)
                if (seen[si] == nci) dup = true;
            if (dup || nci >= l->mod->const_count) return 0;
            if (nseen < 16) seen[nseen++] = nci;
            arr = l->mod->consts[nci].value;
            continue;
        }
        break;
    }
    if (!arr) return 0;
    if (arr->kind == RS_EXPR_ARRAY_LIT) return arr->u.array_lit.elems.count;
    if (arr->kind == RS_EXPR_ARRAY_REPEAT) return arr->u.array_repeat.count;
    return 0;
}
static bool lower_container_name_starts(const char *name, size_t len,
                                        const char *prefix);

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
    Wire ptr = get(l, l->locals[base]).w, pos = get(l, l->locals[index]).w;
    Wire addr = op2(OP_ADD, ptr, first ? op2(OP_ADD, pos, num(first)) : pos);
    return load(scalar(t.len == 4 ? RS_TY_U32 : RS_TY_U64), addr, 0);
}

static size_t const_array_estimate(Lower *l, const RsExpr *e, int depth) {
    if (!e || depth > 8) return 0;
    if (e->kind == RS_EXPR_BORROW)
        return const_array_estimate(l, e->u.borrow.expr, depth + 1);
    if (e->kind == RS_EXPR_ARRAY_LIT) {
        size_t n = e->u.array_lit.elems.count;
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
            n += const_array_estimate(l, e->u.array_lit.elems.items[i],
                                      depth + 1);
        return n;
    }
    if (e->kind == RS_EXPR_ARRAY_REPEAT)
        return e->u.array_repeat.count +
               const_array_estimate(l, e->u.array_repeat.val, depth + 1);
    if (e->kind == RS_EXPR_TUPLE_LIT) {
        size_t n = 0;
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)
            n += 1 + const_array_estimate(l, e->u.tuple_lit.elems.items[i],
                                          depth + 1);
        return n;
    }
    if (e->kind == RS_EXPR_VAR && e->constant) {
        unsigned ci = e->constant - 1;
        if (ci < l->mod->const_count && !l->evaluating[ci]) {
            l->evaluating[ci] = true;
            size_t n = const_array_estimate(l, l->mod->consts[ci].value, depth + 1);
            l->evaluating[ci] = false;
            return n;
        }
    }
    return 0;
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
                    Wire w = call_resolved(l, (int)fi,
                                  hidden ? scalar(RS_TY_VOID) : t, argv, n);
                    if (hidden) return fetch(l, t, dest, 0);
                    return value(t, fp(t) ? w : narrow(t, w));
                }
            }
        }
        {
            /* Default String holds a pointer to "" (non-null, as
             * std code and the Option<String> niche require). */
            const char *snm9 = sd->name;
            size_t snl9 = sd->name_len;
            if (sd->is_instance && sd->template_sid >= 0 &&
                (size_t)sd->template_sid < l->mod->struct_count) {
                snm9 = l->mod->structs[sd->template_sid].name;
                snl9 = l->mod->structs[sd->template_sid].name_len;
            }
            if (lower_name_is_string_like(snm9, snl9)) {
                Wire dest = frame(l, t);
                copy_bytes(dest, WIRE_NONE, layout(l, t).size);
                store(scalar(RS_TY_PTR), dest, 0, literal("", 1));
                return value(t, dest);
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
              memcmp(sd->name, "Weak", 4) == 0 ||
              lower_name_is_string_like(sd->name, sd->name_len) ||
              memcmp(sd->name, "Mutex", 5) == 0 ||
              memcmp(sd->name, "RefCell", 7) == 0 ||
              memcmp(sd->name, "Cell", 4) == 0 ||
              memcmp(sd->name, "UnsafeCell", 10) == 0 ||
              memcmp(sd->name, "Shared", 6) == 0 ||
              memcmp(sd->name, "Waker", 5) == 0 ||
              memcmp(sd->name, "Context", 7) == 0))) {
            Wire dest = frame(l, t);
            store(scalar(RS_TY_PTR), dest, 0, num(0));
            return value(t, dest);
        }
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
        return zero_value(l, t);
    }
    if (t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[t.id];
        char dname[192];
        int dn = snprintf(dname, sizeof(dname), "%.*s__default",
                          (int)ed->name_len, ed->name);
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
                    Wire w = call_resolved(l, (int)fi,
                                  hidden ? scalar(RS_TY_VOID) : t, argv, n);
                    if (hidden) return fetch(l, t, dest, 0);
                    return value(t, fp(t) ? w : narrow(t, w));
                }
            }
        }
        if (ed->variant_count == 0) return value(t, num(0));
        int vid = -1;
        if (ed->derive_default && ed->default_variant >= 0 &&
            (size_t)ed->default_variant < ed->variant_count)
            vid = ed->default_variant;
        else
            vid = rs_find_enum_variant(ed, "None", 4);
        if (vid < 0)
            vid = rs_find_enum_variant(ed, "Ok", 2);
        if (vid < 0) {
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
            vid = 0;
        }
        if (record(l, t)) {
            Wire dest = frame(l, t);
            copy_bytes(dest, WIRE_NONE, layout(l, t).size);
            tag_store(l, dest, t, num(vid));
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
            Type ft = tuple_elem_type(td, i);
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

static Value make_dyn_callable(Lower *l, const RsExpr *e, Type t);
static int find_local_binding(Lower *l, const char *name, size_t len);
static int lower_find_matching_from_fn(Lower *l, Type target, Type src);
static bool lower_is_builtin_cursor(const RsModule *mod, Type t) {
    if (t.kind != RS_TY_STRUCT || t.id < 0 ||
        (size_t)t.id >= mod->struct_count)
        return false;
    const RsStructDef *sd = &mod->structs[t.id];
    if (!sd->is_instance || sd->template_sid < 0 ||
        (size_t)sd->template_sid >= mod->struct_count ||
        sd->template_arg_count < 1)
        return false;
    const RsStructDef *tsd = &mod->structs[sd->template_sid];
    return RS_STR_EQ(tsd->name, tsd->name_len, "Cursor");
}
static bool lower_is_transparent_inner_wrapper(Lower *l, Type rt) {
    if (rt.kind != RS_TY_STRUCT || rt.id < 0 ||
        (size_t)rt.id >= l->mod->struct_count) return false;
    const RsStructDef *sd = &l->mod->structs[rt.id];
    static const char *const names[] = {
        "MaybeUninit", "ManuallyDrop", "AssertUnwindSafe", "Pin",
        "Wrapping", "Saturating", "Reverse"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (lower_container_name_starts(sd->name, sd->name_len, names[i]))
            return true;
    }
    return false;
}
static Value typed_expr(Lower *l, const RsExpr *e, Type t) {
    if (t.kind == RS_TY_DYN && t.id >= 0 && (size_t)t.id < l->mod->dyn_count) {
        const RsDynDef *dd = &l->mod->dyns[t.id];
        const char *dn = dd->trait_name;
        size_t dl = dd->trait_len;
        const char *seg = dn;
        size_t sl = dl;
        for (size_t k = 0; k + 1 < dl; k++) {
            if (dn[k] == '_' && dn[k + 1] == '_') {
                seg = dn + k + 2;
                sl = dl - k - 2;
                k += 1;
            }
        }
        bool fn_trait =

            (RS_STR_EQ(seg, sl, "Fn")) ||
            (RS_STR_EQ(seg, sl, "FnMut")) ||
            (RS_STR_EQ(seg, sl, "FnOnce"));
        if (fn_trait) return make_dyn_callable(l, e, t);
    }
    if (e->kind == RS_EXPR_DEFAULT) return default_value(l, t);
    if (e->kind == RS_EXPR_ASSERT &&
        e->u.assert_expr.cond->kind == RS_EXPR_BOOL &&
        !e->u.assert_expr.cond->u.bool_val) {
        (void)expression(l, e);
        return default_value(l, t);
    }
    if (e->kind == RS_EXPR_METHOD_CALL && !e->callee &&
        e->u.method_call.args.count == 0 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "assume_init") ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "into_inner") &&
          !lower_is_builtin_cursor(l->mod, expr_type(e->u.method_call.receiver)) &&
          lower_is_transparent_inner_wrapper(l, expr_type(e->u.method_call.receiver)) &&
          !lower_is_transparent_inner_wrapper(l, t))))
        return typed_expr(l, e->u.method_call.receiver, t);
    if (e->kind == RS_EXPR_METHOD_CALL && !e->callee &&
        e->u.method_call.args.count == 0 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "into") &&
        !rs_type_is_unresolved(t.kind) && t.kind != RS_TY_VOID) {
        Type src = expr_type(e->u.method_call.receiver);
        if (!rs_type_is_unresolved(src.kind)) {
            if (src.kind == t.kind && src.id == t.id)
                return expression(l, e->u.method_call.receiver);
            if (t.kind == RS_TY_STRUCT && src.kind == RS_TY_STRUCT &&
                t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
                src.id >= 0 && (size_t)src.id < l->mod->struct_count &&
                l->mod->structs[t.id].is_instance &&
                l->mod->structs[t.id].template_sid == src.id) {
                Value av = expression(l, e->u.method_call.receiver);
                Layout tl = layout(l, t), al = layout(l, src);
                if (tl.size == al.size) {
                    Wire dest = frame(l, t);
                    copy_bytes(dest, av.w, tl.size);
                    return value(t, dest);
                }
                return default_value(l, t);
            }
            int fid = lower_find_matching_from_fn(l, t, src);
            if (fid >= 0) {
                const RsFn *ffn = &l->mod->fns[fid];
                Type pt = param_type(&ffn->params[0]);
                Value av = typed_expr(l, e->u.method_call.receiver, pt);
                Wire argv[2];
                unsigned n = 0;
                argv[n++] = av.w;
                if (pair(pt)) argv[n++] = av.hi;
                return call_fn_value(l, fid, t, argv, n);
            }
            if (t.kind == RS_TY_STRUCT && src.kind == RS_TY_STRUCT &&
                t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
                src.id >= 0 && (size_t)src.id < l->mod->struct_count) {
                Value av = expression(l, e->u.method_call.receiver);
                Layout tl = layout(l, t), al = layout(l, src);
                if (tl.size == al.size) {
                    Wire dest = frame(l, t);
                    copy_bytes(dest, av.w, tl.size);
                    return value(t, dest);
                }
            }
            return convert(l, t, expression(l, e->u.method_call.receiver));
        }
        return default_value(l, t);
    }
    if (e->kind == RS_EXPR_BORROW &&
        (t.kind == RS_TY_SLICE || t.kind == RS_TY_ARRAY)) {
        /* Borrow of an array literal with a destination slice/array
         * type: convert elements to the destination element type
         * (e.g. &i64 literals to &dyn Trait) while building it. */
        const RsExpr *inner = e->u.borrow.expr;
        if (inner->kind == RS_EXPR_ARRAY_LIT ||
            inner->kind == RS_EXPR_ARRAY_REPEAT) {
            Type de = element(l, t);
            if (!rs_type_is_unresolved(de.kind)) {
                Type at = { RS_TY_ARRAY, -1, de.kind, de.id,
                            inner->array_len };
                Value av = typed_expr(l, inner, at);
                if (t.kind == RS_TY_SLICE)
                    return (Value){t, av.w, num((int64_t)at.len)};
                return (Value){t, av.w, WIRE_NONE};
            }
        }
    }
    if (e->kind == RS_EXPR_IF) return conditional(l, e, t);
    if (e->kind == RS_EXPR_MATCH) return match_expr(l, e, t);
    if (e->kind == RS_EXPR_TUPLE_LIT && e->u.tuple_lit.elems.count == 0)
        return unit();
    if (e->kind == RS_EXPR_ARRAY_LIT || e->kind == RS_EXPR_ARRAY_REPEAT ||
        e->kind == RS_EXPR_TUPLE_LIT) {
        if (rs_type_is_unresolved(t.kind) || t.kind == RS_TY_VOID) {
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
            return default_value(l, t);
        }
        if (t.kind != e->type && e->kind != RS_EXPR_TUPLE_LIT &&
            e->type == RS_TY_ARRAY) {
            Type at = { RS_TY_ARRAY, -1, e->elem_type, e->elem_struct_id,
                        e->array_len };
            /* Convert elements to the destination element type
             * (e.g. &i64 literals to &dyn Trait), not the source's. */
            if (t.kind == RS_TY_SLICE || t.kind == RS_TY_ARRAY) {
                Type de = element(l, t);
                if (!rs_type_is_unresolved(de.kind)) {
                    at.elem = de.kind;
                    at.elem_id = de.id;
                }
            }
            Value av = typed_expr(l, e, at);
            return convert(l, t, av);
        }
        if (t.kind != e->type)
            cf_micro_diag_error_at(e->span.line, e->span.col, "incompatible literal type");
        /* Repair array length/elem from the literal before allocating
         * the frame: the binding type may carry len=0 (checker infers
         * it from this initializer), and frame size drives layout. */
        if (t.kind == RS_TY_ARRAY && t.len == 0 && e->array_len > 0)
            t.len = e->array_len;
        if (t.kind == RS_TY_ARRAY && t.elem == RS_TY_INFER &&
            e->elem_type != RS_TY_INFER) {
            t.elem = e->elem_type;
            t.elem_id = e->elem_struct_id;
        }
        Wire dest = frame(l, t);
        if (t.kind == RS_TY_TUPLE) {
            const RsTupleDef *td = &l->mod->tuples[t.id];
            if (td->count != e->u.tuple_lit.elems.count)
                cf_micro_diag_error_at(e->span.line, e->span.col,
                    "tuple length mismatch (want id=%d count=%zu, expr type=%d id=%d elems=%zu fn=%s)",
                    t.id, td->count, (int)e->type, e->struct_id,
                    e->u.tuple_lit.elems.count, s_cur_fn ? s_cur_fn : "-");
            Layout r = layout(l, t);
            for (size_t i = 0; i < td->count; i++) {
                Type field = tuple_elem_type(td, i);
                put(l, dest, r.offsets[i], typed_expr(l, e->u.tuple_lit.elems.items[i], field));
            }
        } else {
            if (t.kind == RS_TY_ARRAY && t.len == 0 && e->array_len > 0)
                t.len = e->array_len;
            if (t.kind == RS_TY_ARRAY && t.elem == RS_TY_INFER &&
                e->elem_type != RS_TY_INFER) {
                t.elem = e->elem_type;
                t.elem_id = e->elem_struct_id;
            }
            if (e->kind == RS_EXPR_ARRAY_LIT && e->array_len != t.len &&
                e->u.array_lit.elems.count > 0) {
                Type it0 = expr_type(e->u.array_lit.elems.items[0]);
                if (it0.kind == RS_TY_ARRAY && it0.len > 0 &&
                    e->u.array_lit.elems.count == e->array_len &&
                    e->array_len * it0.len == t.len) {
                    Type inner = it0;
                    inner.elem = t.elem;
                    inner.elem_id = t.elem_id;
                    Layout il = layout(l, inner);
                    for (size_t ai = 0; ai < e->u.array_lit.elems.count; ai++) {
                        Value ev = typed_expr(l, e->u.array_lit.elems.items[ai],
                                              inner);
                        put(l, dest, (int)(ai * il.size), ev);
                    }
                    temp_register(l, dest, t);
                    return value(t, dest);
                }
            }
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
                Wire arr_jb = WIRE_NONE;
                /* Count lives in a real stack frame, not an IR slot:
                 * slots may be promoted across the setjmp edge, which
                 * would lose the prefix length on unwind. */
                Wire arr_count = WIRE_NONE;
                int arr_drop = (el.kind == RS_TY_STRUCT && el.id >= 0 &&
                                (size_t)el.id < l->mod->struct_count)
                                   ? l->drops[el.id] : -1;
                unsigned arr_cleanup = label(), arr_done = label();
                bool arr_guard = arr_drop >= 0 && !(g_cf.cli_flags & CLI_VERILOG);
                if (arr_guard) {
                    /* The jb allocation carries a header past the
                     * jmp_buf: {[512]=count, [520]=dest}. Its address
                     * is a frame offset recomputed on every use, so it
                     * survives longjmp; the destination array itself is
                     * heap allocated so element stores survive too
                     * (frame locals may be promoted to registers that
                     * longjmp restores to setjmp-time values). */
                    arr_jb = stack_bytes(l, 544, 8);
                    size_t bytes = size * t.len;
                    Wire dsz = num(bytes ? bytes : 1);
                    dest = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                 scalar(RS_TY_PTR), &dsz, 1);
                    arr_count = offset(arr_jb, 512);
                    store(scalar(RS_TY_USIZE), arr_count, 0, num(0));
                    store(scalar(RS_TY_PTR), arr_count, 8, dest);
                    Type parms[1] = { scalar(RS_TY_PTR) };
                    int sjid = runtime_cfrt_fn(l, "_setjmp", scalar(RS_TY_I32), parms, 1);
                    Wire sargs[1] = { arr_jb };
                    Wire sr = call(l, true, sjid, scalar(RS_TY_I32), sargs, 1);
                    branch(OP_BRNZ, sr, arr_cleanup);
                    int rgid = runtime_cfrt_fn(l, "cf_panic_register", scalar(RS_TY_VOID),
                                               parms, 1);
                    call(l, true, rgid, scalar(RS_TY_VOID), sargs, 1);
                }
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
                    if (arr_guard) store(scalar(RS_TY_USIZE), arr_count, 0, num((int64_t)i + 1));
                }
                if (arr_guard) {
                    Type parms[1] = { scalar(RS_TY_PTR) };
                    Wire uargs[1] = { arr_jb };
                    int uid = runtime_cfrt_fn(l, "cf_panic_unregister", scalar(RS_TY_VOID),
                                              parms, 1);
                    call(l, true, uid, scalar(RS_TY_VOID), uargs, 1);
                    jump(arr_done);
                    mark(arr_cleanup);
                    Wire dbase = load(scalar(RS_TY_PTR), arr_count, 8);
                    for (size_t di = t.len; di-- > 0;) {
                        unsigned dnext = label();
                        branch(OP_BRZ, cmp(CC_GT, load(scalar(RS_TY_USIZE), arr_count, 0), num((int64_t)di)), dnext);
                        Wire eaddr = offset(dbase, (unsigned)(di * size));
                        call_resolved(l, arr_drop, scalar(RS_TY_VOID), &eaddr, 1);
                        mark(dnext);
                    }
                    Wire zero = num(0);
                    Type iparms[1] = { scalar(RS_TY_I32) };
                    int pid = runtime_cfrt_fn(l, "cf_rust_panic", scalar(RS_TY_VOID),
                                              iparms, 1);
                    call(l, true, pid, scalar(RS_TY_VOID), &zero, 1);
                    mark(arr_done);
                }
            }
        }
        temp_register(l, dest, t);
        return value(t, dest);
    }
    if (e->kind == RS_EXPR_METHOD_CALL && !e->callee &&
        e->u.method_call.args.count == 0 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "into")) {
        Value a = expression(l, e->u.method_call.receiver);
        if (rs_type_is_unresolved(t.kind)) return a;
        if (t.kind == a.type.kind && t.id == a.type.id) return a;
        if (t.kind == RS_TY_STRUCT &&
            (a.type.kind == RS_TY_STRUCT || a.type.kind == RS_TY_PTR) &&
            t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
            a.type.id >= 0 &&
            (a.type.kind == RS_TY_STRUCT
                 ? (size_t)a.type.id < l->mod->struct_count
                 : (size_t)a.type.id < l->mod->ptr_count)) {
            int fid = lower_find_matching_from_fn(l, t, a.type);
            if (fid >= 0) {
                Wire argv[2];
                unsigned n = 0;
                argv[n++] = a.w;
                if (pair(a.type)) argv[n++] = a.hi;
                return call_fn_value(l, fid, t, argv, n);
            }
            if (a.type.kind == RS_TY_STRUCT) {
                Layout tl = layout(l, t), al = layout(l, a.type);
                if (tl.size == al.size) {
                    Wire dest = frame(l, t);
                    copy_bytes(dest, a.w, tl.size);
                    return value(t, dest);
                }
            }
        }
        if (t.kind == RS_TY_ENUM && t.id >= 0 &&
            (size_t)t.id < l->mod->enum_count) {
            const RsEnumDef *oed = &l->mod->enums[t.id];
            int sv = rs_find_enum_variant(oed, "Some", 4);
            if (sv < 0) sv = rs_find_enum_variant(oed, "Ok", 2);
            if (sv >= 0 && oed->variants[sv].has_payload) {
                Type pt = variant_type(&oed->variants[sv]);
                if (pt.kind == a.type.kind &&
                    (pt.kind < RS_TY_STRUCT || pt.id == a.type.id)) {
                    Wire dest = frame(l, t);
                    tag_store(l, dest, t, num(sv));
                    put(l, dest, layout(l, t).offsets[0],
                        convert(l, pt, a));
                    return value(t, dest);
                }
            }
        }
        return convert(l, t, a);
    }
    Value ev = expression(l, e);
    if (rs_type_is_unresolved(ev.type.kind) && !rs_type_is_unresolved(t.kind))
        return default_value(l, t);
    if (t.kind == RS_TY_STRUCT && ev.type.kind == RS_TY_STRUCT &&
        t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
        ev.type.id >= 0 && (size_t)ev.type.id < l->mod->struct_count &&
        t.id != ev.type.id) {
        int fid = lower_find_matching_from_fn(l, t, ev.type);
        if (fid >= 0) {
            Wire argv[2];
            unsigned n = 0;
            argv[n++] = ev.w;
            if (pair(ev.type)) argv[n++] = ev.hi;
            return call_fn_value(l, fid, t, argv, n);
        }
        Layout tl = layout(l, t), fl = layout(l, ev.type);
        if (tl.size == fl.size) {
            Wire dest = frame(l, t);
            copy_bytes(dest, ev.w, tl.size);
            return value(t, dest);
        }
    }
    if (rs_type_is_unresolved(t.kind)) return ev;
    return convert(l, t, ev);
}

/* Discriminant scalar type for a payload enum: repr type if given,
 * else the smallest unsigned type fitting the variant count
 * (matching the layout computation in lower.c). */
static Type enum_discr_type_ed(Lower *l, const RsEnumDef *ed) {
    (void)l;
    if (!ed) return scalar(RS_TY_I32);
    if (!rs_type_is_unresolved(ed->repr_int_type))
        return scalar(ed->repr_int_type);
    size_t vc = ed->variant_count;
    return scalar(vc <= 256 ? RS_TY_U8 : vc <= 65536 ? RS_TY_U16 : RS_TY_U32);
}

static Type enum_discr_type(Lower *l, Type t) {
    if (t.kind != RS_TY_ENUM || t.id < 0 ||
        (size_t)t.id >= l->mod->enum_count)
        return scalar(RS_TY_I32);
    return enum_discr_type_ed(l, &l->mod->enums[t.id]);
}

static void tag_store_ed(Lower *l, Wire dest, const RsEnumDef *ed, Wire v) {
    int ni = -1, si = -1;
    Type pt9;
    if (ed && enum_niche_info(l->mod, ed, &ni, &si, &pt9)) {
        /* Niche: the payload-free variant is the null word; the
         * payload variant's word is written by the payload put. */
        Wire cur = load(scalar(RS_TY_PTR), dest, 0);
        store(scalar(RS_TY_PTR), dest, 0,
              mux(cmp(CC_EQ, v, num(ni)), num(0), cur));
        return;
    }
    store(enum_discr_type_ed(l, ed), dest, 0, v);
}

static Wire tag(Lower *l, Value v) {
    if (!record(l, v.type)) return v.w;
    if (v.type.kind == RS_TY_ENUM && v.type.id >= 0 &&
        (size_t)v.type.id < l->mod->enum_count) {
        int ni = -1, si = -1;
        Type pt9;
        if (enum_niche_info(l->mod, &l->mod->enums[v.type.id],
                            &ni, &si, &pt9)) {
            Wire w = load(scalar(RS_TY_PTR), v.w, 0);
            return mux(cmp(CC_EQ, w, num(0)), num(ni), num(si));
        }
    }
    return load(enum_discr_type(l, v.type), v.w, 0);
}

static void tag_store(Lower *l, Wire dest, Type et, Wire v) {
    if (et.kind == RS_TY_ENUM && et.id >= 0 &&
        (size_t)et.id < l->mod->enum_count)
        tag_store_ed(l, dest, &l->mod->enums[et.id], v);
    else
        store(scalar(RS_TY_I32), dest, 0, v);
}
static Value payload(Lower *l, Value v, int variant) {
    if (v.type.kind != RS_TY_ENUM || v.type.id < 0 ||
        (size_t)v.type.id >= l->mod->enum_count ||
        variant < 0 ||
        (size_t)variant >= l->mod->enums[v.type.id].variant_count) {
        return unit();
    }
    const RsEnumVariant *ev = &l->mod->enums[v.type.id].variants[variant];
    if (!ev->has_payload)
        cf_micro_diag_error_at(l->span.line, l->span.col, "variant has no payload");
    Type t = variant_type(ev);
    return fetch(l, t, v.w, layout(l, v.type).offsets[0]);
}
/* Index values may be newtype wrappers (e.g. StateID(SmallIndex(u32))
 * from regex-automata): unwrap single-field structs to the inner
 * scalar instead of using the wrapper's frame address as the index. */
static Wire lower_index_wire(Lower *l, Value v) {
    for (int depth = 0; depth < 8; depth++) {
        if (v.type.kind != RS_TY_STRUCT || v.type.id < 0 ||
            (size_t)v.type.id >= l->mod->struct_count)
            break;
        const RsStructDef *sd = &l->mod->structs[v.type.id];
        if (sd->field_count != 1) break;
        Type ft = field_type(&sd->fields[0]);
        Layout r = layout(l, v.type);
        v = fetch(l, ft, v.w, (int)r.offsets[0]);
    }
    if (record(l, v.type)) return num(0);
    return convert(l, scalar(RS_TY_USIZE), v).w;
}
/* Match a function name of the form `Type__method`,
 * `Type__ov...__method`, or with a module-hash prefix
 * (`_rs_m...__Type__method`) where `Type` may be unqualified. */
static bool lower_fn_is_type_method(const char *fname, size_t flen,
                                    const char *tname, size_t tlen,
                                    const char *method, size_t mlen) {
    if (!fname || !tname || !method || tlen == 0 || mlen == 0) return false;
    if (flen < tlen + 2 + mlen) return false;
    for (size_t pos = 0; pos + tlen <= flen; pos++) {
        if (memcmp(fname + pos, tname, tlen) != 0) continue;
        if (pos != 0 && !(pos >= 2 && fname[pos - 2] == '_' &&
                          fname[pos - 1] == '_'))
            continue;
        size_t q = pos + tlen;
        if (q + 2 + mlen > flen || fname[q] != '_' || fname[q + 1] != '_')
            continue;
        if (q + 2 + mlen == flen &&
            memcmp(fname + q + 2, method, mlen) == 0)
            return true;
        if (q + 4 + mlen <= flen && fname[q + 2] == 'o' && fname[q + 3] == 'v') {
            for (size_t r = q + 4; r + 2 + mlen <= flen; r++) {
                if (fname[r] == '_' && fname[r + 1] == '_' &&
                    r + 2 + mlen == flen &&
                    memcmp(fname + r + 2, method, mlen) == 0)
                    return true;
            }
        }
    }
    return false;
}

static int lower_find_matching_from_fn_named(Lower *l, Type target, Type src,
                                             const char *tname, size_t tlen) {
    if (!tname || tlen == 0 || tlen + 8 >= 1024) return -1;
    for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
        const RsFn *fn = &l->mod->fns[fi];
        if (fn->param_count != 1) continue;
        if (!lower_fn_is_type_method(fn->name, fn->name_len, tname, tlen,
                                     "from", 4))
            continue;
        Type pt = param_type(&fn->params[0]);
        bool exact = pt.kind == src.kind &&
            ((pt.kind != RS_TY_STRUCT && pt.kind != RS_TY_ENUM &&
              pt.kind != RS_TY_PTR && pt.kind != RS_TY_SLICE &&
              pt.kind != RS_TY_ARRAY) ||
             pt.id == src.id);
        if (exact) return (int)fi;
    }
    if (src.kind >= RS_TY_I8 && src.kind <= RS_TY_U128) {
        int fallback = -1;
        for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
            const RsFn *fn = &l->mod->fns[fi];
            if (fn->param_count != 1) continue;
            if (!lower_fn_is_type_method(fn->name, fn->name_len, tname, tlen,
                                         "from", 4))
                continue;
            Type pt = param_type(&fn->params[0]);
            if (pt.kind >= RS_TY_I8 && pt.kind <= RS_TY_U128) {
                if (pt.kind == RS_TY_I32) return (int)fi;
                if (fallback < 0) fallback = (int)fi;
            }
        }
        if (fallback >= 0) return fallback;
    }
    if (src.kind == RS_TY_F64) {
        for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
            const RsFn *fn = &l->mod->fns[fi];
            if (fn->param_count != 1) continue;
            if (!lower_fn_is_type_method(fn->name, fn->name_len, tname, tlen,
                                         "from", 4))
                continue;
            if (param_type(&fn->params[0]).kind == RS_TY_F32) return (int)fi;
        }
    }
    return -1;
}

static int lower_find_matching_from_fn(Lower *l, Type target, Type src) {
    const char *tname = NULL;
    size_t tlen = 0;
    int tpl_id = -1;
    if (target.kind == RS_TY_STRUCT && target.id >= 0 &&
        (size_t)target.id < l->mod->struct_count) {
        const RsStructDef *sd = &l->mod->structs[target.id];
        tname = sd->name;
        tlen = sd->name_len;
        tpl_id = sd->is_instance ? sd->template_sid : -1;
    } else if (target.kind == RS_TY_ENUM && target.id >= 0 &&
               (size_t)target.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[target.id];
        tname = ed->name;
        tlen = ed->name_len;
        tpl_id = ed->is_instance ? ed->template_eid : -1;
    } else {
        return -1;
    }
    int fid = lower_find_matching_from_fn_named(l, target, src, tname, tlen);
    if (fid >= 0 || tpl_id < 0) return fid;
    /* Instance names never match `<Template>__from` fn names; retry
     * with the template's own name. */
    if (target.kind == RS_TY_STRUCT && (size_t)tpl_id < l->mod->struct_count)
        return lower_find_matching_from_fn_named(
            l, target, src, l->mod->structs[tpl_id].name,
            l->mod->structs[tpl_id].name_len);
    if (target.kind == RS_TY_ENUM && (size_t)tpl_id < l->mod->enum_count)
        return lower_find_matching_from_fn_named(
            l, target, src, l->mod->enums[tpl_id].name,
            l->mod->enums[tpl_id].name_len);
    return -1;
}

static Value lower_newtype_from(Lower *l, Type t, Value a, int depth) {
    if (depth > 8 || t.kind != RS_TY_STRUCT || t.id < 0 ||
        (size_t)t.id >= l->mod->struct_count ||
        l->mod->structs[t.id].field_count != 1)
        return convert(l, t, a);
    const RsStructField *f = &l->mod->structs[t.id].fields[0];
    Type ft = field_type(f);
    Value fv;
    int fid = lower_find_matching_from_fn(l, ft, a.type);
    if (fid >= 0) {
        Wire argv[2];
        unsigned n = 0;
        argv[n++] = a.w;
        if (pair(a.type)) argv[n++] = a.hi;
        fv = call_fn_value(l, fid, ft, argv, n);
    } else if (ft.kind == RS_TY_STRUCT) {
        fv = lower_newtype_from(l, ft, a, depth + 1);
    } else {
        fv = convert(l, ft, a);
    }
    Wire dest = frame(l, t);
    put(l, dest, (int)layout(l, t).offsets[0], fv);
    return value(t, dest);
}

static bool lower_path_is_ident(const char *name, size_t len,
                                const char *ident) {
    if (!name || !len) return false;
    const char *base = name;
    size_t bl = len;
    for (size_t i = 0; i + 1 < len; i++) {
        if (name[i] == ':' && name[i + 1] == ':') {
            base = name + i + 2;
            bl = len - i - 2;
            i = 0;
        }
    }
    size_t start = 0;
    if (RS_STR_PREFIX_GT(base, bl, "_rs_m")) {
        for (size_t i = 5; i + 1 < bl; i++) {
            if (base[i] == '_' && base[i + 1] == '_') {
                start = i + 2;
                break;
            }
        }
    }
    for (size_t i = start; i + 1 < bl; i++) {
        if (base[i] == '_' && base[i + 1] == '_') {
            bl = i;
            break;
        }
    }
    base += start;
    bl -= start;
    size_t il = strlen(ident);
    return rs_slice_eq(base, bl, ident, il);
}

static bool lower_duration_type(Lower *l, Type t, Type *out_t) {
    if (t.kind == RS_TY_PTR && t.id >= 0 &&
        (size_t)t.id < l->mod->ptr_count) {
        t = type(l->mod->ptrs[t.id].elem_type,
                 l->mod->ptrs[t.id].elem_struct_id);
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        lower_container_name_starts(l->mod->structs[t.id].name,
                                    l->mod->structs[t.id].name_len,
                                    "Duration")) {
        if (out_t) *out_t = t;
        return true;
    }
    return false;
}

static Value lower_duration_make(Lower *l, Type t, Wire secs, Wire nanos) {
    Layout dl = layout(l, t);
    Wire dest = frame(l, t);
    put(l, dest, (int)dl.offsets[0],
        value(scalar(RS_TY_U64), secs));
    put(l, dest, (int)dl.offsets[1],
        value(scalar(RS_TY_U32), nanos));
    return value(t, dest);
}

static Value lower_duration_field(Lower *l, Type t, Wire addr, int field) {
    Layout dl = layout(l, t);
    if (field == 0)
        return value(scalar(RS_TY_U64),
                     load(scalar(RS_TY_U64), offset(addr, dl.offsets[0]), 0));
    return value(scalar(RS_TY_U32),
                 load(scalar(RS_TY_U32), offset(addr, dl.offsets[1]), 0));
}

static bool lower_instant_type(Lower *l, Type t, Type *out_t) {
    if (t.kind == RS_TY_PTR && t.id >= 0 &&
        (size_t)t.id < l->mod->ptr_count) {
        t = type(l->mod->ptrs[t.id].elem_type,
                 l->mod->ptrs[t.id].elem_struct_id);
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        lower_container_name_starts(l->mod->structs[t.id].name,
                                    l->mod->structs[t.id].name_len,
                                    "Instant")) {
        if (out_t) *out_t = t;
        return true;
    }
    return false;
}
static Wire lower_instant_total_ns(Lower *l, Type inst_t, Wire addr) {
    Wire secs = lower_duration_field(l, inst_t, addr, 0).w;
    Wire nanos = convert(l, scalar(RS_TY_U64),
                         lower_duration_field(l, inst_t, addr, 1)).w;
    return op2(OP_ADD, op2(OP_MUL, secs, num(1000000000)), nanos);
}
static Value lower_instant_from_total_ns(Lower *l, Type inst_t, Wire total) {
    Wire secs = op2(OP_UDIV, total, num(1000000000));
    Wire nanos = convert(l, scalar(RS_TY_U32),
                         value(scalar(RS_TY_U64),
                               op2(OP_UMOD, total, num(1000000000)))).w;
    return lower_duration_make(l, inst_t, secs, nanos);
}
static Value lower_instant_now(Lower *l, Type inst_t) {
    int fid = runtime_cfrt_fn(l, "cf_rust_now_ns", scalar(RS_TY_I64), NULL, 0);
    Wire ns = call(l, true, fid, scalar(RS_TY_I64), NULL, 0);
    Wire u = convert(l, scalar(RS_TY_U64),
                     value(scalar(RS_TY_I64), ns)).w;
    return lower_instant_from_total_ns(l, inst_t, u);
}
static Wire lower_instant_diff_ns(Lower *l, Type inst_t, Value a, Value b,
                                  Wire *out_lt) {
    Wire ta = lower_instant_total_ns(l, inst_t, a.w);
    Wire tb = lower_instant_total_ns(l, inst_t, b.w);
    Wire diff = op2(OP_SUB, ta, tb);
    Wire lt = cmp(CC_LT, ta, tb);
    if (out_lt) *out_lt = lt;
    return mux(lt, num(0), diff);
}
static Value vec_from_value(Lower *l, Type t, Type et, Value src) {
    Wire data = num(0);
    Wire slen = num(0);
    Type set_t = et;
    if (src.type.kind == RS_TY_STRUCT) {
        Type vet;
        if (lower_vec_info(l, src.type, &vet)) {
            Wire sh = load(scalar(RS_TY_PTR), src.w, 0);
            data = vec_data_of(l, sh);
            slen = vec_len_of(l, sh);
            set_t = vet;
        }
    } else if (src.type.kind == RS_TY_SLICE) {
        data = src.w;
        slen = src.hi;
        set_t = element(l, src.type);
    } else if (src.type.kind == RS_TY_ARRAY) {
        data = src.w;
        slen = num((int64_t)src.type.len);
        set_t = element(l, src.type);
    }
    Wire dest = frame(l, t);
    vec_init_field(l, dest, et, slen);
    Binding i = temporary(l, scalar(RS_TY_USIZE));
    set(l, i, value(scalar(RS_TY_USIZE), num(0)));
    unsigned loop = label(), done = label();
    mark(loop);
    Wire cur = get(l, i).w;
    branch(OP_BRNZ, cmp(CC_GE, cur, slen), done);
    Value iv = fetch(l, set_t, indexed(l, data, set_t, cur), 0);
    vec_push_field(l, dest, et, convert(l, et, iv));
    set(l, i, value(scalar(RS_TY_USIZE), op2(OP_ADD, cur, num(1))));
    jump(loop);
    mark(done);
    return value(t, dest);
}

/* Extract (data,len) from a String/str/array-ish value for
 * C-string consumers (process Command/Args). */
static void str_ptr_len(Lower *l, const RsExpr *e, Value v,

                        Wire *data_out, Wire *len_out) {

    Wire data = v.w;

    Wire len = v.hi;

    if (v.type.kind == RS_TY_STRUCT && v.type.id >= 0 &&

        (size_t)v.type.id < l->mod->struct_count &&

        lower_struct_is_string_like(&l->mod->structs[v.type.id])) {

        data = load(scalar(RS_TY_PTR), v.w, 0);

len = load(scalar(RS_TY_USIZE), v.w, 8);

    } else if (v.type.kind == RS_TY_ARRAY) {

        len = num((int64_t)(v.type.len ? v.type.len : e->array_len));

    } else if (v.type.kind == RS_TY_PTR && v.type.id >= 0 &&

               (size_t)v.type.id < l->mod->ptr_count) {

        const RsPtrDef *pd9 = &l->mod->ptrs[v.type.id];

        if (pd9->elem_type == RS_TY_STRUCT && pd9->elem_struct_id >= 0 &&

            (size_t)pd9->elem_struct_id < l->mod->struct_count &&

            lower_struct_is_string_like(
                &l->mod->structs[pd9->elem_struct_id])) {

            data = load(scalar(RS_TY_PTR), v.w, 0);

len = load(scalar(RS_TY_USIZE), v.w, 8);

        } else if (pd9->elem_type == RS_TY_SLICE) {

            data = load(scalar(RS_TY_PTR), v.w, 0);

            len = load(scalar(RS_TY_USIZE), v.w, 8);

        } else if (pd9->elem_type == RS_TY_ARRAY) {

            unsigned alen9 = pd9->arr_len ? pd9->arr_len : v.type.len;

            len = num((int64_t)alen9);

        }

    }

    if ((v.type.kind == RS_TY_STRUCT && v.type.id >= 0 &&

         (size_t)v.type.id < l->mod->struct_count &&

         (lower_container_name_starts(l->mod->structs[v.type.id].name,

                                    l->mod->structs[v.type.id].name_len, "Vec")))) {

        Wire vh9 = load(scalar(RS_TY_PTR), v.w, 0);


        data = vec_data_of(l, vh9);

        len = vec_len_of(l, vh9);

    } else if (v.type.kind == RS_TY_PTR && v.type.id >= 0 &&

               (size_t)v.type.id < l->mod->ptr_count &&

               l->mod->ptrs[v.type.id].elem_type == RS_TY_STRUCT &&

               l->mod->ptrs[v.type.id].elem_struct_id >= 0 &&

               (size_t)l->mod->ptrs[v.type.id].elem_struct_id <

                   l->mod->struct_count &&

               lower_container_name_starts(

                   l->mod->structs[l->mod->ptrs[v.type.id].elem_struct_id].name,

                   l->mod->structs[l->mod->ptrs[v.type.id].elem_struct_id].name_len,

                   "Vec")) {

        Wire vh9 = load(scalar(RS_TY_PTR), v.w, 0);


        data = vec_data_of(l, vh9);

        len = vec_len_of(l, vh9);

    }


    if (len == WIRE_NONE)

        len = call(l, true, runtime_strlen(), scalar(RS_TY_USIZE), &data, 1);

    *data_out = data;

    *len_out = len;

}

/* Pattern argument bytes for str/String methods: accepts either a
 * &str/String-backed value or a char literal/expression (encoded to UTF-8). */
static void str_pattern_bytes(Lower *l, const RsExpr *e, Value v,
                              Wire *data_out, Wire *len_out) {
    if ((e && e->type == RS_TY_CHAR) || v.type.kind == RS_TY_CHAR) {
        Wire buf = stack_bytes(l, 4, 1);
        Type ep[2] = { scalar(RS_TY_U32), scalar(RS_TY_PTR) };
        Wire cp = convert(l, scalar(RS_TY_U32), v).w;
        Wire ea[2] = { cp, buf };
        Wire n = call(l, true,
                      runtime_cfrt_fn(l, "cf_rust_char_encode",
                                      scalar(RS_TY_I32), ep, 2),
                      scalar(RS_TY_I32), ea, 2);
        *data_out = buf;
        *len_out = convert(l, scalar(RS_TY_USIZE),
                           value(scalar(RS_TY_I32), n)).w;
        return;
    }
    str_ptr_len(l, e, v, data_out, len_out);
}

/* Byte substring search for str/String contains (mode 0),
 * starts_with (1) and ends_with (2). */
static Value str_search9(Lower *l, Wire hay, Wire hlen, Wire needle,
                         Wire nlen, int mode) {
    Binding res9 = temporary(l, scalar(RS_TY_BOOL));
    Binding i9 = temporary(l, scalar(RS_TY_USIZE));
    Binding j9 = temporary(l, scalar(RS_TY_USIZE));
    Binding ok9 = temporary(l, scalar(RS_TY_BOOL));
    unsigned loop9 = label(), done9 = label(), nexti9 = label();
    unsigned inner9 = label(), mismatch9 = label(), inner_done9 = label();

    set(l, res9, value(scalar(RS_TY_BOOL), num(0)));
    set(l, i9, value(scalar(RS_TY_USIZE),
                     mode == 2 ? op2(OP_SUB, hlen, nlen) : num(0)));
    branch(OP_BRNZ, cmp(CC_GT, nlen, hlen), done9);
    mark(loop9);
    if (mode == 2)
        branch(OP_BRNZ, cmp(CC_GT, get(l, i9).w, op2(OP_SUB, hlen, nlen)), done9);
    else if (mode == 1)
        branch(OP_BRNZ, cmp(CC_NE, get(l, i9).w, num(0)), done9);
    else
        branch(OP_BRNZ, cmp(CC_GT, get(l, i9).w, op2(OP_SUB, hlen, nlen)), done9);
    set(l, j9, value(scalar(RS_TY_USIZE), num(0)));
    set(l, ok9, value(scalar(RS_TY_BOOL), num(1)));
    mark(inner9);
    branch(OP_BRNZ, cmp(CC_EQ, get(l, j9).w, nlen), inner_done9);
    {
        Wire hb9 = indexed(l, hay, scalar(RS_TY_U8),
                           op2(OP_ADD, get(l, i9).w, get(l, j9).w));
        Wire nb9 = indexed(l, needle, scalar(RS_TY_U8), get(l, j9).w);
        Wire hv9 = fetch(l, scalar(RS_TY_U8), hb9, 0).w;
        Wire nv9 = fetch(l, scalar(RS_TY_U8), nb9, 0).w;

        branch(OP_BRNZ, cmp(CC_NE, hv9, nv9), mismatch9);
    }
    set(l, j9, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, j9).w, num(1))));
    jump(inner9);
    mark(mismatch9);
    set(l, ok9, value(scalar(RS_TY_BOOL), num(0)));
    mark(inner_done9);
    branch(OP_BRZ, get(l, ok9).w, nexti9);
    set(l, res9, value(scalar(RS_TY_BOOL), num(1)));
    jump(done9);
    mark(nexti9);
    set(l, i9, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, i9).w, num(1))));
    jump(loop9);
    mark(done9);
    return get(l, res9);
}

static Value dyn_method(Lower *l, const RsExpr *e, Value recv,
                        const RsExprList *arg_exprs);
static bool lower_shared_type_is(const RsStructDef *sd, const char *base) {
    if (!sd) return false;
    size_t bl = strlen(base);
    if (sd->name_len == bl && memcmp(sd->name, base, bl) == 0) return true;
    if (sd->name_len > bl + 2 && memcmp(sd->name, base, bl) == 0 &&
        sd->name[bl] == '_' && sd->name[bl + 1] == '_') return true;
    if (sd->is_instance && sd->template_sid >= 0) {
        const char *n = sd->name;
        for (size_t i = 0; i + 1 < sd->name_len; i++)
            if (n[i] == '_' && n[i + 1] == '_') return false;
    }
    return false;
}
static Type lower_shared_inner_type(const RsStructDef *sd) {
    if (sd && sd->is_instance && sd->template_arg_count >= 1)
        return (Type){sd->template_args[0], sd->template_arg_sids[0],
                      sd->template_arg_elem_types[0],
                      sd->template_arg_elem_sids[0],
                      sd->template_arg_array_lens[0]};
    return (Type){RS_TY_INFER, -1, RS_TY_INFER, -1, 0};
}
static unsigned lower_shared_meta_off(Lower *l, Type inner) {
    unsigned bytes = layout(l, inner).size;
    unsigned off = (bytes + 7u) & ~7u;
    return off ? off : 8u;
}
static Wire lower_shared_handle_from_value(Lower *l, Value av) {
    if (av.type.kind != RS_TY_PTR && av.type.kind != RS_TY_STRUCT) return num(0);
    if (av.type.kind == RS_TY_PTR && av.type.id >= 0 &&
        (size_t)av.type.id < l->mod->ptr_count &&
        l->mod->ptrs[av.type.id].elem_type != RS_TY_STRUCT &&
        l->mod->ptrs[av.type.id].elem_type != RS_TY_PTR)
        return av.w;
    return load(scalar(RS_TY_PTR), av.w, 0);
}
static Wire lower_utf8_check_wire(Lower *l, Wire d, Wire n,
                                  Wire vup_slot, Wire elen_slot) {
    Type ptypes[4] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                       scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
    Wire pargs[4] = { d, n, vup_slot, elen_slot };
    Wire ok = call(l, true,
                   runtime_cfrt_fn(l, "cf_rust_utf8_check",
                                   scalar(RS_TY_I32), ptypes, 4),
                   scalar(RS_TY_I32), pargs, 4);
    return cmp(CC_NE, ok, num(0));
}
static Wire lower_bytes_dup_wire(Lower *l, Wire d, Wire n) {
    Type ptypes[2] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
    Wire pargs[2] = { d, n };
    return call(l, true,
                runtime_cfrt_fn(l, "cf_rust_bytes_dup",
                                scalar(RS_TY_PTR), ptypes, 2),
                scalar(RS_TY_PTR), pargs, 2);
}
static Value lower_string_from_bytes(Lower *l, Type rt, Wire d, Wire n) {
    if (rt.kind != RS_TY_STRUCT || rt.id < 0 ||
        (size_t)rt.id >= l->mod->struct_count)
        return default_value(l, rt);
    Wire buf = lower_bytes_dup_wire(l, d, n);
    Wire dest = frame(l, rt);
    Layout rl = layout(l, rt);
    store(scalar(RS_TY_PTR), dest, (int)rl.offsets[0], buf);
    if (rl.size >= 16)
        store(scalar(RS_TY_USIZE), dest, (int)rl.offsets[1], n);
    return value(rt, dest);
}
static Value lower_result_from_utf8(Lower *l, Type rt, Wire d, Wire n,
                                    Value slice_src) {
    const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                            (size_t)rt.id < l->mod->enum_count)
                               ? &l->mod->enums[rt.id] : NULL;
    if (!red) return default_value(l, rt);
    int ok_v = rs_find_enum_variant(red, "Ok", 2);
    int err_v = rs_find_enum_variant(red, "Err", 3);
    if (ok_v < 0 || err_v < 0) return default_value(l, rt);
    Wire dest = frame(l, rt);
    Layout rl = layout(l, rt);
    Wire vup_slot = stack_bytes(l, 8, 8);
    Wire elen_slot = stack_bytes(l, 4, 4);
    unsigned good = label(), done = label();
    branch(OP_BRNZ, lower_utf8_check_wire(l, d, n, vup_slot, elen_slot), good);
    tag_store(l, dest, rt, num(err_v));
    {
        Type ept = variant_type(&red->variants[err_v]);
        Value ev;
        if (ept.kind == RS_TY_STRUCT && ept.id >= 0 &&
            (size_t)ept.id < l->mod->struct_count &&
            l->mod->structs[ept.id].field_count >= 2) {
            const RsStructDef *esd = &l->mod->structs[ept.id];
            Layout el = layout(l, ept);
            Wire ef = frame(l, ept);
            Wire vup = load(scalar(RS_TY_USIZE), vup_slot, 0);
            Wire elen32 = load(scalar(RS_TY_I32), elen_slot, 0);
            Wire elen64 = convert(l, scalar(RS_TY_I64),
                                  value(scalar(RS_TY_I32), elen32)).w;
            if (esd->field_count >= 4) {
                Wire bytes = lower_bytes_dup_wire(l, d, n);
                store(scalar(RS_TY_PTR), ef, (int)el.offsets[0], bytes);
                store(scalar(RS_TY_USIZE), ef, (int)el.offsets[1], n);
                store(scalar(RS_TY_USIZE), ef, (int)el.offsets[2], vup);
                store(scalar(RS_TY_I64), ef, (int)el.offsets[3], elen64);
            } else {
                store(scalar(RS_TY_USIZE), ef, (int)el.offsets[0], vup);
                store(scalar(RS_TY_I64), ef, (int)el.offsets[1], elen64);
            }
            ev = value(ept, ef);
        } else {
            ev = default_value(l, ept);
        }
        put(l, dest, (int)rl.offsets[0], ev);
    }
    jump(done);
    mark(good);
    tag_store(l, dest, rt, num(ok_v));
    Type pt = variant_type(&red->variants[ok_v]);
    Value ok_val;
    if (pt.kind == RS_TY_SLICE) {
        ok_val = convert(l, pt, slice_src);
    } else {
        ok_val = lower_string_from_bytes(l, pt, d, n);
    }
    put(l, dest, (int)rl.offsets[0], ok_val);
    mark(done);
    return value(rt, dest);
}

/* Convert a string/slice/byte-view source to an owned String while
 * replacing invalid UTF-8 subsequences with U+FFFD. */
static Value lower_utf8_lossy_value(Lower *l, Type rt, const RsExpr *src_e,
                                    Value src_v) {
    Wire d = WIRE_NONE, n = WIRE_NONE;
    str_ptr_len(l, src_e, src_v, &d, &n);
    Wire outlen = stack_bytes(l, 8, 8);
    Type ptypes[3] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                       scalar(RS_TY_PTR) };
    Wire pargs[3] = { d, n, outlen };
    Wire outp = call(l, true,
                     runtime_cfrt_fn(l, "cf_rust_utf8_lossy",
                                     scalar(RS_TY_PTR), ptypes, 3),
                     scalar(RS_TY_PTR), pargs, 3);
    Wire nl = load(scalar(RS_TY_USIZE), outlen, 0);
    Wire dest = frame(l, rt);
    Layout rl = layout(l, rt);
    store(scalar(RS_TY_PTR), dest, (int)rl.offsets[0], outp);
    if (rl.size >= 16)
        store(scalar(RS_TY_USIZE), dest, (int)rl.offsets[1], nl);
    return value(rt, dest);
}
static Value lower_fs_status_result(Lower *l, Type rt, Wire rc) {
    const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                            (size_t)rt.id < l->mod->enum_count)
                               ? &l->mod->enums[rt.id] : NULL;
    Wire dest = frame(l, rt);
    copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
    if (!red) return value(rt, dest);
    int okv = rs_find_enum_variant(red, "Ok", 2);
    int errv = rs_find_enum_variant(red, "Err", 3);
    if (okv < 0) okv = 0;
    if (errv < 0) errv = 1;
    unsigned err = label(), done = label();
    branch(OP_BRNZ, rc, err);
    tag_store(l, dest, rt, num(okv));
    jump(done);
    mark(err);
    tag_store(l, dest, rt, num(errv));
    mark(done);
    return value(rt, dest);
}

static Value lower_result_ok_value(Lower *l, Type rt, Value payload) {
    const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                            (size_t)rt.id < l->mod->enum_count)
                               ? &l->mod->enums[rt.id] : NULL;
    Wire dest = frame(l, rt);
    copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
    if (!red) return value(rt, dest);
    int okv = rs_find_enum_variant(red, "Ok", 2);
    if (okv < 0) return value(rt, dest);
    tag_store(l, dest, rt, num(okv));
    if (red->variants[okv].has_payload) {
        Type pt = variant_type(&red->variants[okv]);
        put(l, dest, (int)layout(l, rt).offsets[0],
            convert(l, pt, payload));
    }
    return value(rt, dest);
}

/* Result<Struct{handle: ptr}, io::Error> from a non-null handle pointer. */
static Value lower_handle_result(Lower *l, Type rt, Wire handle) {
    const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                            (size_t)rt.id < l->mod->enum_count)
                               ? &l->mod->enums[rt.id] : NULL;
    if (!red) return default_value(l, rt);
    int okv = rs_find_enum_variant(red, "Ok", 2);
    int errv = rs_find_enum_variant(red, "Err", 3);
    if (okv < 0) okv = 0;
    if (errv < 0) errv = 1;
    Wire dest = frame(l, rt);
    copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
    unsigned ok_l = label(), done = label();
    branch(OP_BRNZ, handle, ok_l);
    tag_store(l, dest, rt, num(errv));
    jump(done);
    mark(ok_l);
    tag_store(l, dest, rt, num(okv));
    if (red->variants[okv].has_payload) {
        Type pt = variant_type(&red->variants[okv]);
        Wire pf = frame(l, pt);
        copy_bytes(pf, WIRE_NONE, layout(l, pt).size);
        store(scalar(RS_TY_PTR), pf, 0, handle);
        put(l, dest, (int)layout(l, rt).offsets[0], value(pt, pf));
    }
    mark(done);
    return value(rt, dest);
}

/* Result<PathBuf, io::Error> from (path pointer, length); NULL means Err. */
static Value lower_path_result(Lower *l, Type rt, Wire data, Wire len) {
    const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                            (size_t)rt.id < l->mod->enum_count)
                               ? &l->mod->enums[rt.id] : NULL;
    if (!red) return default_value(l, rt);
    int okv = rs_find_enum_variant(red, "Ok", 2);
    int errv = rs_find_enum_variant(red, "Err", 3);
    if (okv < 0) okv = 0;
    if (errv < 0) errv = 1;
    Wire dest = frame(l, rt);
    copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
    unsigned ok_l = label(), done = label();
    branch(OP_BRNZ, data, ok_l);
    tag_store(l, dest, rt, num(errv));
    jump(done);
    mark(ok_l);
    tag_store(l, dest, rt, num(okv));
    if (red->variants[okv].has_payload) {
        Type pt = variant_type(&red->variants[okv]);
        Wire pf = frame(l, pt);
        copy_bytes(pf, WIRE_NONE, layout(l, pt).size);
        store(scalar(RS_TY_PTR), pf, 0, data);
        if (layout(l, pt).size >= 16)
            store(scalar(RS_TY_USIZE), pf, 8, len);
        put(l, dest, (int)layout(l, rt).offsets[0], value(pt, pf));
    }
    mark(done);
    return value(rt, dest);
}

static Value lower_fs_metadata_result(Lower *l, Type rt, Wire data, Wire len,
                                      bool follow) {
    Type ap[3] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE), scalar(RS_TY_I32) };
    Wire aa[3] = { data, len, num(follow ? 1 : 0) };
    Wire md = call(l, true,
                   runtime_cfrt_fn(l, "cf_rust_metadata_new",
                                   scalar(RS_TY_PTR), ap, 3),
                   scalar(RS_TY_PTR), aa, 3);
    return lower_handle_result(l, rt, md);
}

static Value lower_fs_readdir_result(Lower *l, Type rt, Wire data, Wire len) {
    Type ap[2] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
    Wire aa[2] = { data, len };
    Wire rd = call(l, true,
                   runtime_cfrt_fn(l, "cf_rust_fs_read_dir",
                                   scalar(RS_TY_PTR), ap, 2),
                   scalar(RS_TY_PTR), aa, 2);
    return lower_handle_result(l, rt, rd);
}

static Value lower_fs_canonicalize_result(Lower *l, Type rt, Wire data, Wire len) {
    Wire outl = stack_bytes(l, 8, 8);
    store(scalar(RS_TY_USIZE), outl, 0, num(0));
    Type ap[3] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE), scalar(RS_TY_PTR) };
    Wire aa[3] = { data, len, outl };
    Wire np = call(l, true,
                   runtime_cfrt_fn(l, "cf_rust_fs_canonicalize",
                                   scalar(RS_TY_PTR), ap, 3),
                   scalar(RS_TY_PTR), aa, 3);
    Wire nl = load(scalar(RS_TY_USIZE), outl, 0);
    return lower_path_result(l, rt, np, nl);
}

static Value path_expr(Lower *l, const RsExpr *e) {
    if (e->u.path.is_call && e->u.path.args.count == 1 &&
        RS_STR_EQ(e->u.path.member, e->u.path.member_len, "new") &&
        (lower_path_is_ident(e->u.path.type_name, e->u.path.type_len, "BufReader") ||
         lower_path_is_ident(e->u.path.type_name, e->u.path.type_len, "BufWriter"))) {
        return expression(l, e->u.path.args.items[0]);
    }
    if (e->u.path.is_call && e->u.path.args.count == 1 &&
        (RS_STR_EQ(e->u.path.member, e->u.path.member_len, "open") ||
         RS_STR_EQ(e->u.path.member, e->u.path.member_len, "create")) &&
        lower_path_is_ident(e->u.path.type_name, e->u.path.type_len, "File")) {
        const RsExpr *parg9 = e->u.path.args.items[0];
        Value pv9 = expression(l, parg9);
        Wire pd9 = WIRE_NONE, pl9 = num(0);
        str_ptr_len(l, parg9, pv9, &pd9, &pl9);
        Wire pbuf9 = call(l, true, runtime_alloc_fn("malloc", 1, true),
                          scalar(RS_TY_PTR), &(Wire){op2(OP_ADD, pl9, num(1))}, 1);
        Wire cp9 = call(l, true, runtime_alloc_fn("memcpy", 3, true),
                        scalar(RS_TY_PTR), (Wire[]){pbuf9, pd9, pl9}, 3);
        (void)cp9;
        store(scalar(RS_TY_U8), op2(OP_ADD, pbuf9, pl9), 0, num(0));
        bool create9 = RS_STR_EQ(e->u.path.member, e->u.path.member_len, "create");
        Type fpt9[3] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE), scalar(RS_TY_I32) };
        Wire fat9[3] = { pbuf9, pl9, num(create9 ? 1 : 0) };
        Wire handle9 = call(l, true,
                            runtime_cfrt_fn(l, "cf_rust_file_open",
                                            scalar(RS_TY_PTR), fpt9, 3),
                            scalar(RS_TY_PTR), fat9, 3);
        Type rt9 = expr_type(e);
        const RsEnumDef *red9 = (rt9.kind == RS_TY_ENUM && rt9.id >= 0 &&
                                 (size_t)rt9.id < l->mod->enum_count)
                                    ? &l->mod->enums[rt9.id] : NULL;
        if (!red9) return default_value(l, rt9);
        int okv9 = rs_find_enum_variant(red9, "Ok", 2);
        int errv9 = rs_find_enum_variant(red9, "Err", 3);
        if (okv9 < 0) okv9 = 0;
        if (errv9 < 0) errv9 = 1;
        Wire dest9 = frame(l, rt9);
        copy_bytes(dest9, WIRE_NONE, layout(l, rt9).size);
        unsigned ok_l9 = label(), done9 = label();
        branch(OP_BRNZ, handle9, ok_l9);
        tag_store(l, dest9, rt9, num(errv9));
        jump(done9);
        mark(ok_l9);
        tag_store(l, dest9, rt9, num(okv9));
        if (red9->variants[okv9].has_payload) {
            Type ft9 = variant_type(&red9->variants[okv9]);
            Wire ff9 = frame(l, ft9);
            copy_bytes(ff9, WIRE_NONE, layout(l, ft9).size);
            store(scalar(RS_TY_PTR), ff9, 0, handle9);
            put(l, dest9, (int)layout(l, rt9).offsets[0], value(ft9, ff9));
        }
        mark(done9);
        return value(rt9, dest9);
    }
    if (e->u.path.is_call && e->u.path.args.count == 1 &&
        RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from_utf8_lossy") &&
        lower_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                            "String")) {
        Value av = expression(l, e->u.path.args.items[0]);
        Type rt = expr_type(e);
        if (rs_type_is_unresolved(rt.kind) || rt.kind != RS_TY_STRUCT) {
            int ssid = rs_find_struct(l->mod, "String", 6);
            rt = type(RS_TY_STRUCT, ssid);
        }
        return lower_utf8_lossy_value(l, rt, e->u.path.args.items[0], av);
    }
    if (e->u.path.is_call && e->u.path.args.count == 1 &&
        (RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from_utf8") ||
         RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from_utf8_unchecked")) &&
        lower_path_is_ident(e->u.path.type_name, e->u.path.type_len, "String")) {
        Value av = expression(l, e->u.path.args.items[0]);
        Wire d = WIRE_NONE, n = WIRE_NONE;
        str_ptr_len(l, e->u.path.args.items[0], av, &d, &n);
        if (RS_STR_EQ(e->u.path.member, e->u.path.member_len,
                      "from_utf8_unchecked")) {
            Type rt = expr_type(e);
            if (rs_type_is_unresolved(rt.kind) || rt.kind != RS_TY_STRUCT) {
                int ssid = rs_find_struct(l->mod, "String", 6);
                rt = type(RS_TY_STRUCT, ssid);
            }
            return lower_string_from_bytes(l, rt, d, n);
        }
        return lower_result_from_utf8(l, expr_type(e), d, n, av);
    }
    if (e->u.path.is_call && e->u.path.type_name &&
        lower_path_is_ident(e->u.path.type_name, e->u.path.type_len, "PathBuf") &&
        RS_STR_EQ(e->u.path.member, e->u.path.member_len, "new") &&
        e->u.path.args.count == 0) {
        Type rt = expr_type(e);
        return lower_string_from_bytes(l, rt, literal("", 1), num(0));
    }
    if (e->u.path.is_call && e->u.path.type_name &&
        lower_path_is_ident(e->u.path.type_name, e->u.path.type_len, "PathBuf") &&
        RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from") &&
        e->u.path.args.count == 1) {
        Value av = expression(l, e->u.path.args.items[0]);
        Wire d = WIRE_NONE, n = WIRE_NONE;
        str_ptr_len(l, e->u.path.args.items[0], av, &d, &n);
        return lower_string_from_bytes(l, expr_type(e), d, n);
    }
    if (e->u.path.is_call && e->u.path.args.count == 1 &&
        e->u.path.type_name &&
        (RS_STR_EQ(e->u.path.member, e->u.path.member_len, "new") ||
         RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from") ||
         RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from_bytes")) &&
        (lower_path_is_ident(e->u.path.type_name, e->u.path.type_len, "OsStr") ||
         lower_path_is_ident(e->u.path.type_name, e->u.path.type_len, "Path"))) {
        Value av = expression(l, e->u.path.args.items[0]);
        Wire d = WIRE_NONE, n = WIRE_NONE;
        str_ptr_len(l, e->u.path.args.items[0], av, &d, &n);
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
            (size_t)rt.id < l->mod->struct_count &&
            lower_struct_is_string_like(&l->mod->structs[rt.id]))
            return lower_string_from_bytes(l, rt, d, n);
        return (Value){rt, d, n};
    }
    if (e->u.path.is_call && RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from") &&
        e->u.path.type_name && e->u.path.args.count == 1 &&
        lower_path_is_ident(e->u.path.type_name, e->u.path.type_len, "String")) {
        /* String::from(&str/String): the From template has no body;
         * convert the argument to String directly. */
        return convert(l, expr_type(e), expression(l, e->u.path.args.items[0]));
    }


    /* The !e->callee gate used to let a checker-resolved empty
     * prelude template shadow this intercept for bare
     * `process::exit` spellings (via `use std::process::{self}`),
     * making exit a no-op. The std path spelling is already
     * desugared at parse time, so this intercept only ever sees
     * bare spellings and prelude templates. */
    if (e->u.path.is_call && RS_STR_EQ(e->u.path.member, e->u.path.member_len, "exit") &&
        e->u.path.type_name &&
        lower_path_is_ident(e->u.path.type_name, e->u.path.type_len, "process")) {
        /* std::process::exit(code): flush via libc exit. */
        Wire code9 = e->u.path.args.count >= 1
            ? convert(l, scalar(RS_TY_I32), expression(l, e->u.path.args.items[0])).w
            : num(0);
        Type et9[1] = { scalar(RS_TY_I32) };
        (void)call(l, true, runtime("exit", false), scalar(RS_TY_VOID), &code9, 1);
        (void)et9;
        return unit();
    }

    if (e->callee && e->u.path.args.count >= 1 &&
        e->u.path.type_name &&
        rs_find_trait(l->mod, e->u.path.type_name, e->u.path.type_len) >= 0) {
        /* UFCS on a trait object (`Foo::test(a)` with a: &dyn Foo):
         * dispatch like a method call instead of invoking the
         * trait template with the fat pair as `self`. The trait-path
         * requirement keeps inherent assoc calls (`Outer::new(&x)`)
         * on the normal invoke path even when an argument is &dyn. */
        RsExpr *a0e = e->u.path.args.items[0];
        Type a0t = expr_type(a0e);
        bool dyn_arg = a0t.kind == RS_TY_DYN ||
            (a0t.kind == RS_TY_PTR && a0t.id >= 0 &&
             (size_t)a0t.id < l->mod->ptr_count &&
             l->mod->ptrs[a0t.id].elem_type == RS_TY_DYN);
        if (dyn_arg) {
            Value av9 = expression(l, a0e);
            Value inner9 = av9;
            if (av9.type.kind == RS_TY_PTR && av9.hi == WIRE_NONE &&
                av9.type.id >= 0 &&
                (size_t)av9.type.id < l->mod->ptr_count)
                inner9 = fetch(l, type(RS_TY_DYN,
                                       l->mod->ptrs[av9.type.id].elem_struct_id),
                               av9.w, 0);
            RsExpr me9;
            memset(&me9, 0, sizeof(me9));
            me9.kind = RS_EXPR_METHOD_CALL;
            me9.span = e->span;
            me9.type = e->type;
            me9.struct_id = e->struct_id;
            me9.u.method_call.receiver = a0e;
            me9.u.method_call.name = e->u.path.member;
            me9.u.method_call.name_len = e->u.path.member_len;
            RsExprList rest9 = e->u.path.args;
            rest9.items += 1;
            rest9.count -= 1;
            if (rest9.count > MAX_CALL_ARGS)
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "too many dyn method arguments");
            Value any_out9;
            if (any_dyn_method(l, &me9, &any_out9)) return any_out9;
            return dyn_method(l, &me9, inner9, &rest9);
        }
    }
    if (e->callee) {
        return invoke(l, e->callee, NULL, &e->u.path.args);
    }
    Type t = expr_type(e);
    if ((RS_STR_EQ(e->u.path.member, e->u.path.member_len, "null")) ||
         (RS_STR_EQ(e->u.path.member, e->u.path.member_len, "null_mut")) ||
         (RS_STR_EQ(e->u.path.member, e->u.path.member_len, "dangling"))) {
        for (size_t ai = 0; ai < e->u.path.args.count; ai++)
            (void)expression(l, e->u.path.args.items[ai]);
        if (t.kind == RS_TY_PTR) return value(t, num(0));
        return value(scalar(RS_TY_PTR), num(0));
    }
    if (e->u.path.is_call && e->u.path.type_name &&
        lower_path_is_ident(e->u.path.type_name, e->u.path.type_len, "Stdio") &&
        ((RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from") &&
          e->u.path.args.count == 1) ||
         (e->u.path.args.count == 0 &&
          (RS_STR_EQ(e->u.path.member, e->u.path.member_len, "null") ||
           RS_STR_EQ(e->u.path.member, e->u.path.member_len, "piped") ||
           RS_STR_EQ(e->u.path.member, e->u.path.member_len, "inherit"))))) {
        for (size_t ai9 = 0; ai9 < e->u.path.args.count; ai9++)
            (void)expression(l, e->u.path.args.items[ai9]);
        Type rt = expr_type(e);
        if (rs_type_is_unresolved(rt.kind) || rt.kind != RS_TY_STRUCT) {
            int ssid9 = rs_find_struct(l->mod, "Stdio", 6);
            rt = type(RS_TY_STRUCT, ssid9);
        }
        return default_value(l, rt);
    }
    if (e->u.path.is_call &&
        ((RS_STR_EQ(e->u.path.member, e->u.path.member_len, "new")) ||
         (RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from")))) {
        const char *tn = e->u.path.type_name;
        size_t tl = e->u.path.type_len;
        for (size_t si = 0; si + 1 < tl; si++)
            if (tn[si] == '_' && tn[si + 1] == '_') { tn += si + 2; tl -= si + 2; si = 0; }
        if (RS_STR_PREFIX(tn, tl, "Atomic") && !rs_type_is_unresolved(t.kind)) {
            if (e->u.path.args.count >= 1)
                return convert(l, t, expression(l, e->u.path.args.items[0]));
            return default_value(l, t);
        }
        if (RS_STR_EQ(tn, tl, "Command") &&

            RS_STR_EQ(e->u.path.member, e->u.path.member_len, "new") &&

            e->u.path.args.count >= 1) {

            Type ct9_cmd = t;

            if (rs_type_is_unresolved(ct9_cmd.kind)) {

                int csid9 = rs_find_struct(l->mod, "Command", 7);

                if (csid9 >= 0) ct9_cmd = type(RS_TY_STRUCT, csid9);

            }

            if (!rs_type_is_unresolved(ct9_cmd.kind)) {

                Value av = expression(l, e->u.path.args.items[0]);

                Wire data9 = WIRE_NONE, len9 = WIRE_NONE;

                str_ptr_len(l, e->u.path.args.items[0], av, &data9, &len9);

                Type p9[2] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };

                Wire a9[2] = { data9, len9 };

                Wire cmd9 = call(l, true,

                                   runtime_cfrt_fn(l, "cf_rust_command_new",

                                                   scalar(RS_TY_PTR), p9, 2),

                                   scalar(RS_TY_PTR), a9, 2);

                Wire dest9 = frame(l, ct9_cmd);

                store(scalar(RS_TY_PTR), dest9, 0, cmd9);

                return value(ct9_cmd, dest9);

            }

        }

        /* io::stdout() / io::stderr() handles. */
        if (e->u.path.is_call && (RS_STR_EQ(e->u.path.member, e->u.path.member_len, "stdout") ||

             RS_STR_EQ(e->u.path.member, e->u.path.member_len, "stderr")) &&

            t.kind == RS_TY_STRUCT && t.id >= 0) {

            Wire d9 = frame(l, t);

            store(scalar(RS_TY_PTR), d9, 0, num(0));

            return value(t, d9);

        }

    }
    if (rs_type_is_unresolved(t.kind)) {
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
        return default_value(l, t);
    }
    {
        Type vet;
        if (e->u.path.is_call && lower_vec_info(l, t, &vet)) {
            const char *m = e->u.path.member;
            size_t ml = e->u.path.member_len;
            if (RS_STR_EQ(m, ml, "new")) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Wire dest = frame(l, t);
                vec_init_field(l, dest, vet, num(0));
                return value(t, dest);
            }
            if (RS_STR_EQ(m, ml, "with_capacity") &&
                e->u.path.args.count == 1) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Wire cap = convert(l, scalar(RS_TY_USIZE),
                                   expression(l, e->u.path.args.items[0])).w;
                Wire dest = frame(l, t);
                vec_init_field(l, dest, vet, cap);
                return value(t, dest);
            }
            if ((RS_STR_EQ(m, ml, "from")) ||
                (RS_STR_EQ(m, ml, "from_iter"))) {
                if (e->u.path.args.count == 1) {
                    RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                    Value src = expression(l, e->u.path.args.items[0]);
                    return vec_from_value(l, t, vet, src);
                }
            }
            if (RS_STR_EQ(m, ml, "from_elem") &&
                e->u.path.args.count == 2) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Value val = typed_expr(l, e->u.path.args.items[0], vet);
                Wire cnt = convert(l, scalar(RS_TY_USIZE),
                                   expression(l, e->u.path.args.items[1])).w;
                Wire dest = frame(l, t);
                vec_repeat_field(l, dest, vet, val, cnt);
                return value(t, dest);
            }
        }
    }
    if (lower_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                            "Duration") &&
        t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        lower_container_name_starts(l->mod->structs[t.id].name,
                                    l->mod->structs[t.id].name_len,
                                    "Duration")) {
        RS_SHIM(RS_SHIM_LOWER_STD_DURATION, e->span);
        const char *dm = e->u.path.member;
        size_t dml = e->u.path.member_len;
        if (!e->u.path.is_call) {
            if (RS_STR_EQ(dm, dml, "MAX"))
                return lower_duration_make(l, t, num((int64_t)UINT64_MAX),
                                           num(999999999));
            return lower_duration_make(l, t, num(0), num(0));
        }
        if (RS_STR_EQ(dm, dml, "new") &&
            e->u.path.args.count >= 2) {
            Value sv = convert(l, scalar(RS_TY_U64),
                               expression(l, e->u.path.args.items[0]));
            Value nv = convert(l, scalar(RS_TY_U64),
                               expression(l, e->u.path.args.items[1]));
            Wire carry = op2(OP_UDIV, nv.w, num(1000000000));
            Wire rem = op2(OP_UMOD, nv.w, num(1000000000));
            Wire secs = op2(OP_ADD, sv.w, carry);
            return lower_duration_make(l, t, secs,
                                       convert(l, scalar(RS_TY_U32),
                                               value(scalar(RS_TY_U64), rem)).w);
        }
        if (e->u.path.args.count >= 1) {
            Value av = convert(l, scalar(RS_TY_U64),
                               expression(l, e->u.path.args.items[0]));
            Wire secs = av.w;
            Wire nanos = num(0);
            if (RS_STR_EQ(dm, dml, "from_millis")) {
                secs = op2(OP_UDIV, av.w, num(1000));
                nanos = op2(OP_MUL, op2(OP_UMOD, av.w, num(1000)),
                            num(1000000));
            } else if (RS_STR_EQ(dm, dml, "from_micros")) {
                secs = op2(OP_UDIV, av.w, num(1000000));
                nanos = op2(OP_MUL, op2(OP_UMOD, av.w, num(1000000)),
                            num(1000));
            } else if (RS_STR_EQ(dm, dml, "from_nanos")) {
                secs = op2(OP_UDIV, av.w, num(1000000000));
                nanos = op2(OP_UMOD, av.w, num(1000000000));
            }
            return lower_duration_make(l, t, secs,
                                       convert(l, scalar(RS_TY_U32),
                                               value(scalar(RS_TY_U64), nanos)).w);
        }
        return lower_duration_make(l, t, num(0), num(0));
    }
    if (lower_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                            "Instant") &&
        t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        lower_container_name_starts(l->mod->structs[t.id].name,
                                    l->mod->structs[t.id].name_len,
                                    "Instant")) {
        RS_SHIM(RS_SHIM_LOWER_STD_DURATION, e->span);
        if (e->u.path.is_call &&
            RS_STR_EQ(e->u.path.member, e->u.path.member_len, "now"))
            return lower_instant_now(l, t);
        return lower_duration_make(l, t, num(0), num(0));
    }
    bool box_path = (RS_STR_EQ(e->u.path.type_name, e->u.path.type_len, "Box")) ||
                    (RS_STR_PREFIX_GT(e->u.path.type_name, e->u.path.type_len, "Box__"));
    if (e->u.path.is_call && box_path &&
        e->u.path.args.count == 1 &&
        RS_STR_EQ(e->u.path.member, e->u.path.member_len, "new")) {
        if (g_cf.cli_flags & CLI_VERILOG)
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "Box::new is not supported with --verilog");
        Value val = expression(l, e->u.path.args.items[0]);
        const RsStructField *hf = &l->mod->structs[t.id].fields[0];


        if (hf->elem_type == RS_TY_DYN && hf->elem_struct_id >= 0) {
            /* Box<dyn Iterator> from a slice-typed into_iter() (or a
             * concrete iter struct): materialize a real iter frame
             * in the box allocation and tag it with the iter struct
             * hash, so dyn_method can dispatch by iter_def. */
            {
                const RsDynDef *dd9 = &l->mod->dyns[hf->elem_struct_id];
                bool iter_struct9 = val.type.kind == RS_TY_STRUCT &&
                    val.type.id >= 0 &&
                    (size_t)val.type.id < l->mod->struct_count &&
                    l->mod->structs[val.type.id].iter_def > 0;
                if (lower_trait_name_eq(dd9->trait_name, dd9->trait_len,
                                        "Iterator", 8) &&
                    (iter_struct9 || val.type.kind == RS_TY_SLICE)) {
                    Value itf9 = iter_struct9
                        ? val
                        : iter_slice_from_value_ex(l, val, -1);
                    uint32_t bsz9 = layout(l, itf9.type).size;
                    if (!bsz9) bsz9 = 1;
                    Wire sz9 = num(bsz9);
                    Wire mem9 = call(l, true,
                                     runtime_alloc_fn("malloc", 1, true),
                                     scalar(RS_TY_PTR), &sz9, 1);
                    put(l, mem9, 0, itf9);
                    const RsStructDef *isd9 = &l->mod->structs[itf9.type.id];
                    Value dynv9 = (Value){type(RS_TY_DYN, hf->elem_struct_id),
                                          mem9,
                                          num(lower_type_hash(isd9->name,
                                                              isd9->name_len))};
                    Wire dest9 = frame(l, t);
                    put(l, dest9, 0, dynv9);
                    return value(t, dest9);
                }
            }
            uint32_t bytes = layout(l, val.type).size;
            if (!bytes) bytes = 1;
            Wire sz = num(bytes);
            Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                            scalar(RS_TY_PTR), &sz, 1);
            put(l, mem, 0, val);
            Value dynv = convert(l, type(RS_TY_DYN, hf->elem_struct_id),
                                 value(val.type, mem));

            /* The closure value's hi word carries fid+1 for dyn Fn
             * dispatch; convert() cannot recover it from the heap
             * cell pointer, so restore it here. */

            if (val.hi != WIRE_NONE) dynv.hi = val.hi;
            else {
                const RsExpr *arg9 = e->u.path.args.items[0];
                if (arg9 && arg9->kind == RS_EXPR_VAR)
                    for (size_t k9 = 0; k9 < l->mod->fn_count; k9++)
                        if (rs_slice_eq(l->mod->fns[k9].name, l->mod->fns[k9].name_len, arg9->u.var.name, arg9->u.var.len)) {
                            dynv.hi = num((uint64_t)k9 + 1);
                            break;
                        }
            }


            Wire dest = frame(l, t);
            put(l, dest, 0, dynv);
            return value(t, dest);
        }
        Type elem = type(hf->elem_type, hf->elem_struct_id);
        Type bpt;
        if (lower_box_pointee(l, t, &bpt) && bpt.kind == RS_TY_ARRAY)
            elem = bpt;
        /* A slice pointee's data is a fat pair inline in the Box
         * frame: word 0 = heap data pointer, word 1 = length. The
         * allocation holds the elements themselves (the argument
         * arrives contextualized as a slice pair, so copy its data
         * words, not the pair); the length comes from the argument. */
        if (elem.kind == RS_TY_SLICE &&
            (val.type.kind == RS_TY_ARRAY || val.type.kind == RS_TY_SLICE)) {
            Type et = element(l, elem);
            unsigned esz = layout(l, et).size;
            if (!esz) esz = 1;
            bool array = val.type.kind == RS_TY_ARRAY;
            Wire count = array ? num(val.type.len) : val.hi;
            size_t bytes = esz * val.type.len;
            Wire sz = array ? num(bytes ? bytes : 1) : op2(OP_MUL, count, num(esz));
            Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                            scalar(RS_TY_PTR), &sz, 1);
            if (array) {
                copy_bytes(mem, val.w, bytes);
                temp_unregister(l, val.w);
            } else {
                Wire margs[3] = { mem, val.w, sz };
                (void)call(l, true, runtime_alloc_fn("memcpy", 3, true),
                           scalar(RS_TY_PTR), margs, 3);
            }
            Wire dest = frame(l, t);
            store(scalar(RS_TY_PTR), dest, 0, mem);
            store(scalar(RS_TY_USIZE), dest, 8, count);
            return value(t, dest);
        }
        if (elem.kind == RS_TY_STRUCT && elem.id >= 0 &&
            (size_t)elem.id < l->mod->struct_count &&
            struct_has_unsized_tail(l->mod, elem.id) &&
            val.type.kind == RS_TY_STRUCT && val.type.id >= 0 &&
            (size_t)val.type.id < l->mod->struct_count &&
            dst_unsizing_fields(l, elem.id, val.type.id, NULL)) {
            Wire dstf = dst_frame_from_sized(l, elem.id, val.type.id, val.w);
            uint32_t dbytes = layout(l, elem).size;
            if (!dbytes) dbytes = 1;
            Wire dsz = num(dbytes);
            Wire dmem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                             scalar(RS_TY_PTR), &dsz, 1);
            copy_bytes(dmem, dstf, dbytes);
            Wire dest = frame(l, t);
            store(scalar(RS_TY_PTR), dest, 0, dmem);
            return value(t, dest);
        }
        uint32_t bytes = layout(l, elem).size;
        if (!bytes) bytes = 1;
        /* A closure/fn value boxed through a placeholder pointee
         * (PTR-to-void) still needs its fat pair stored whole. */
        if (pair(val.type) && bytes < 16) bytes = 16;
        int cfid9 = -1;
        if (val.hi == WIRE_NONE) {
            const RsExpr *a9 = e->u.path.args.items[0];
            if (a9 && a9->kind == RS_EXPR_VAR)
                for (size_t k9 = 0; k9 < l->mod->fn_count; k9++)
                    if (rs_slice_eq(l->mod->fns[k9].name, l->mod->fns[k9].name_len, a9->u.var.name, a9->u.var.len)) {
                        cfid9 = (int)k9;
                        break;
                    }
            if (cfid9 >= 0 && bytes < 16) bytes = 16;
        }
        Wire sz = num(bytes);
        Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true), scalar(RS_TY_PTR), &sz, 1);
        /* Placeholder-pointee closure: the plain closure value carries
         * no env (captures are forwarded by name at direct calls), so
         * materialize the capture env like make_dyn_callable does. */
        bool ph9 = hf->elem_type == RS_TY_PTR && hf->elem_struct_id >= 0 &&
                   (size_t)hf->elem_struct_id < l->mod->ptr_count &&
                   (l->mod->ptrs[hf->elem_struct_id].elem_type == RS_TY_VOID ||
                    rs_type_is_unresolved(
                        l->mod->ptrs[hf->elem_struct_id].elem_type));
        if (ph9 && cfid9 >= 0 &&
            l->mod->fns[cfid9].closure_cap_count > 0) {
            const RsFn *cfn9 = &l->mod->fns[cfid9];
            size_t ca9 = cfn9->param_count >= cfn9->closure_cap_count
                             ? (cfn9->param_count - cfn9->closure_cap_count)
                             : 0;
            Wire env9 = stack_bytes(
                l, (uint32_t)(cfn9->closure_cap_count * 16), 8);
            for (size_t ci9 = 0; ci9 < cfn9->closure_cap_count; ci9++) {
                const RsParam *pr9 = &cfn9->params[ca9 + ci9];
                int li9 = find_local_binding(l, pr9->name, pr9->name_len);
                if (li9 < 0) continue;
                Type ct9 = param_type(pr9);
                Value cv9 = convert(l, ct9, get(l, l->locals[li9]));
                iter_store_value(l, env9, (unsigned)(ci9 * 16), ct9, cv9);
            }
            store(scalar(RS_TY_PTR), mem, 0, env9);
        } else {
            put(l, mem, 0, val);
        }
        if (cfid9 >= 0)
            store(scalar(RS_TY_U64), mem, 8, num((uint64_t)cfid9 + 1));
        temp_unregister(l, val.w);
        Wire dest = frame(l, t);
        store(scalar(RS_TY_PTR), dest, 0, mem);
        return value(t, dest);
    }
    if (e->u.path.is_call && box_path &&
        e->u.path.args.count == 1 &&
        RS_STR_EQ(e->u.path.member, e->u.path.member_len, "into_raw")) {
        Value boxv = expression(l, e->u.path.args.items[0]);
        Wire ptr = load(scalar(RS_TY_PTR), boxv.w, 0);
        return value(t, ptr);
    }
    {
        bool shared_path =
            lower_container_name_starts(e->u.path.type_name,
                                        e->u.path.type_len, "Arc") ||
            lower_container_name_starts(e->u.path.type_name,
                                        e->u.path.type_len, "Weak") ||
            lower_container_name_starts(e->u.path.type_name,
                                        e->u.path.type_len, "Rc") ||
            lower_container_name_starts(e->u.path.type_name,
                                        e->u.path.type_len, "Mutex") ||
            lower_container_name_starts(e->u.path.type_name,
                                        e->u.path.type_len, "RefCell") ||
            lower_container_name_starts(e->u.path.type_name,
                                        e->u.path.type_len, "Cell") ||
            lower_container_name_starts(e->u.path.type_name,
                                        e->u.path.type_len, "UnsafeCell") ||
            lower_container_name_starts(e->u.path.type_name,
                                        e->u.path.type_len, "Shared");
        if (shared_path && e->u.path.is_call && e->u.path.args.count == 1 &&
            ((RS_STR_EQ(e->u.path.member, e->u.path.member_len, "as_ptr")) ||
             (RS_STR_EQ(e->u.path.member, e->u.path.member_len, "as_mut_ptr")) ||
             (RS_STR_EQ(e->u.path.member, e->u.path.member_len, "into_raw")))) {
            Value a = expression(l, e->u.path.args.items[0]);
            if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
                (size_t)a.type.id < l->mod->struct_count) {
                const RsStructDef *asd = &l->mod->structs[a.type.id];
                if (asd->field_count >= 1 && asd->fields[0].type == RS_TY_PTR) {
                    Wire handle = load(scalar(RS_TY_PTR), a.w, 0);
                    return value(t.kind == RS_TY_PTR ? t : scalar(RS_TY_PTR),
                                 handle);
                }
            }
            if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
                (size_t)a.type.id < l->mod->ptr_count) {
                const RsPtrDef *apd = &l->mod->ptrs[a.type.id];
                if (apd->elem_type == RS_TY_STRUCT && apd->elem_struct_id >= 0 &&
                    (size_t)apd->elem_struct_id < l->mod->struct_count) {
                    const RsStructDef *asd =
                        &l->mod->structs[apd->elem_struct_id];
                    if (asd->field_count >= 1 && asd->fields[0].type == RS_TY_PTR) {
                        Wire handle = load(scalar(RS_TY_PTR), a.w, 0);
                        return value(t.kind == RS_TY_PTR ? t : scalar(RS_TY_PTR),
                                     handle);
                    }
                }
                if (t.kind == RS_TY_PTR) return convert(l, t, a);
            }
            if (a.type.kind == RS_TY_PTR && t.kind == RS_TY_PTR)
                return convert(l, t, a);
            Type elem = t.kind == RS_TY_PTR ? element(l, t) : a.type;
            uint32_t bytes = layout(l, elem).size;
            if (!bytes) bytes = 1;
            Wire sz = num(bytes);
            Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                            scalar(RS_TY_PTR), &sz, 1);
            put(l, mem, 0, a);
            return value(t, mem);
        }
        if (shared_path && e->u.path.is_call && e->u.path.args.count == 1 &&
            RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from_raw")) {
            Value a = expression(l, e->u.path.args.items[0]);
            if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
                (size_t)t.id < l->mod->struct_count &&
                l->mod->structs[t.id].field_count >= 1 &&
                l->mod->structs[t.id].fields[0].type == RS_TY_PTR) {
                Wire dest = frame(l, t);
                store(scalar(RS_TY_PTR), dest, 0, a.w);
                return value(t, dest);
            }
            if (t.kind == RS_TY_PTR) {
                Type elem = element(l, t);
                Value v = fetch(l, elem, a.w, 0);
                return value(t, v.w);
            }
            return fetch(l, t, a.w, 0);
        }
        if (shared_path && e->u.path.is_call && e->u.path.args.count == 1 &&
            RS_STR_EQ(e->u.path.member, e->u.path.member_len, "new") &&
            t.kind == RS_TY_STRUCT && t.id >= 0 &&
            (size_t)t.id < l->mod->struct_count &&
            l->mod->structs[t.id].field_count >= 1) {
            const RsStructDef *csd3 = &l->mod->structs[t.id];
            bool is_cell3 =
                (RS_STR_PREFIX(csd3->name, csd3->name_len, "Cell") &&
                 (csd3->name_len == 4 || csd3->name[4] == '_')) ||
                (RS_STR_PREFIX(csd3->name, csd3->name_len, "UnsafeCell") &&
                 (csd3->name_len == 10 || csd3->name[10] == '_')) ||
                lower_shared_type_is(csd3, "RefCell") ||
                lower_shared_type_is(csd3, "Mutex") ||
                lower_shared_type_is(csd3, "RwLock") ||
                lower_shared_type_is(csd3, "OnceLock");
            if (is_cell3) {
                Type inner3 = lower_shared_inner_type(csd3);
                Value val3 = expression(l, e->u.path.args.items[0]);
                if (rs_type_is_unresolved(inner3.kind) ||
                    inner3.kind == RS_TY_INFER)
                    inner3 = val3.type;
                unsigned bytes3 = layout(l, inner3).size;
                if (!bytes3) bytes3 = 1;
                unsigned meta3 = (bytes3 + 7u) & ~7u;
                if (!meta3) meta3 = 8u;
                Wire sz3 = num((uint32_t)(meta3 + 8u));
                Wire mem3 = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                 scalar(RS_TY_PTR), &sz3, 1);
                put(l, mem3, 0, convert(l, inner3, val3));
                store(scalar(RS_TY_U64), offset(mem3, (int)meta3), 0, num(0));
                Wire dest3 = frame(l, t);
                store(scalar(RS_TY_PTR), dest3, 0, mem3);
                return value(t, dest3);
            }
            if ((lower_shared_type_is(csd3, "Arc") ||
                 lower_shared_type_is(csd3, "Rc") ||
                 lower_shared_type_is(csd3, "Weak")) &&
                e->u.path.args.count == 1) {
                Type inner3 = lower_shared_inner_type(csd3);
                Value val3 = expression(l, e->u.path.args.items[0]);
                if (rs_type_is_unresolved(inner3.kind) ||
                    inner3.kind == RS_TY_INFER)
                    inner3 = val3.type;
                unsigned bytes3 = layout(l, inner3).size;
                unsigned meta3 = (bytes3 + 7u) & ~7u;
                if (!meta3) meta3 = 8u;
                Wire sz3 = num((uint32_t)(meta3 + 16u));
                Wire mem3 = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                 scalar(RS_TY_PTR), &sz3, 1);
                put(l, mem3, 0, convert(l, inner3, val3));
                int strong_init = lower_shared_type_is(csd3, "Weak") ? 0 : 1;
                store(scalar(RS_TY_I64), offset(mem3, (int)meta3), 0,
                      num(strong_init));
                store(scalar(RS_TY_I64), offset(mem3, (int)meta3 + 8), 0, num(1));
                Wire dest3 = frame(l, t);
                store(scalar(RS_TY_PTR), dest3, 0, mem3);
                return value(t, dest3);
            }
        }
        if (shared_path && e->u.path.is_call && e->u.path.args.count == 1 &&
            (RS_STR_EQ(e->u.path.member, e->u.path.member_len, "strong_count") ||
             RS_STR_EQ(e->u.path.member, e->u.path.member_len, "weak_count"))) {
            Value av = expression(l, e->u.path.args.items[0]);
            Type inner3 = type(RS_TY_UNKNOWN, -1);
            int sid3 = -1;
            if (av.type.kind == RS_TY_PTR && av.type.id >= 0 &&
                (size_t)av.type.id < l->mod->ptr_count) {
                sid3 = l->mod->ptrs[av.type.id].elem_struct_id;
            } else if (av.type.kind == RS_TY_STRUCT) {
                sid3 = av.type.id;
            }
            if (sid3 >= 0 && (size_t)sid3 < l->mod->struct_count)
                inner3 = lower_shared_inner_type(&l->mod->structs[sid3]);
            unsigned meta3 = lower_shared_meta_off(l, inner3);
            Wire handle3 = lower_shared_handle_from_value(l, av);
            bool isweak = RS_STR_EQ(e->u.path.member,
                                    e->u.path.member_len, "weak_count");
            Wire cnt3 = load(scalar(RS_TY_I64),
                             offset(handle3, (int)meta3 + (isweak ? 8 : 0)), 0);
            return value(scalar(RS_TY_USIZE),
                         convert(l, scalar(RS_TY_USIZE),
                                 value(scalar(RS_TY_I64), cnt3)).w);
        }
        if (shared_path && e->u.path.is_call && e->u.path.args.count == 1 &&
            RS_STR_EQ(e->u.path.member, e->u.path.member_len, "downgrade")) {
            Value av = expression(l, e->u.path.args.items[0]);
            Wire handle3 = lower_shared_handle_from_value(l, av);
            Type inner3 = type(RS_TY_UNKNOWN, -1);
            if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
                (size_t)t.id < l->mod->struct_count)
                inner3 = lower_shared_inner_type(&l->mod->structs[t.id]);
            if ((rs_type_is_unresolved(inner3.kind) || inner3.kind == RS_TY_INFER) &&
                av.type.kind == RS_TY_PTR && av.type.id >= 0 &&
                (size_t)av.type.id < l->mod->ptr_count) {
                int rsid = l->mod->ptrs[av.type.id].elem_struct_id;
                if (rsid >= 0 && (size_t)rsid < l->mod->struct_count)
                    inner3 = lower_shared_inner_type(&l->mod->structs[rsid]);
            }
            unsigned meta3 = lower_shared_meta_off(l, inner3);
            Wire wc3 = load(scalar(RS_TY_I64), offset(handle3, (int)meta3 + 8), 0);
            store(scalar(RS_TY_I64), offset(handle3, (int)meta3 + 8), 0,
                  op2(OP_ADD, wc3, num(1)));
            if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
                (size_t)t.id < l->mod->struct_count) {
                Wire dest3 = frame(l, t);
                store(scalar(RS_TY_PTR), dest3, 0, handle3);
                return value(t, dest3);
            }
            return default_value(l, t);
        }
        if (shared_path && e->u.path.is_call && e->u.path.args.count == 1 &&
            RS_STR_EQ(e->u.path.member, e->u.path.member_len, "clone")) {
            Value a = expression(l, e->u.path.args.items[0]);
            if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
                (size_t)t.id < l->mod->struct_count &&
                (lower_shared_type_is(&l->mod->structs[t.id], "Rc") ||
                 lower_shared_type_is(&l->mod->structs[t.id], "Arc"))) {
                Wire handle3 = lower_shared_handle_from_value(l, a);
                Type inner3 = lower_shared_inner_type(&l->mod->structs[t.id]);
                unsigned meta3 = lower_shared_meta_off(l, inner3);
                Wire sc3 = load(scalar(RS_TY_I64), offset(handle3, (int)meta3), 0);
                store(scalar(RS_TY_I64), offset(handle3, (int)meta3), 0,
                      op2(OP_ADD, sc3, num(1)));
                Wire dest3 = frame(l, t);
                store(scalar(RS_TY_PTR), dest3, 0, handle3);
                return value(t, dest3);
            }
            if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
                (size_t)a.type.id < l->mod->ptr_count &&
                l->mod->ptrs[a.type.id].elem_type == t.kind &&
                l->mod->ptrs[a.type.id].elem_struct_id == t.id) {
                if (record(l, t)) {
                    Wire dest = frame(l, t);
                    copy_bytes(dest, a.w, layout(l, t).size);
                    return value(t, dest);
                }
                return value(t, load(scalar(RS_TY_PTR), a.w, 0));
            }
            return convert(l, t, a);
        }
    }
    {
        RsTypeKind prim = rs_parse_type_name(e->u.path.type_name,
                                              e->u.path.type_len);
        if (prim != RS_TY_INFER && e->u.path.is_call &&
            e->u.path.args.count == 1 &&
            RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from")) {
            Value a = expression(l, e->u.path.args.items[0]);
            return convert(l, scalar(prim), a);
        }
        if (prim != RS_TY_INFER && e->u.path.is_call &&
            e->u.path.args.count == 1 &&
            RS_STR_EQ(e->u.path.member, e->u.path.member_len, "try_from") &&
            t.kind == RS_TY_ENUM && t.id >= 0 &&
            (size_t)t.id < l->mod->enum_count) {
            Value a = expression(l, e->u.path.args.items[0]);
            const RsEnumDef *ed = &l->mod->enums[t.id];
            int ok_v = rs_find_enum_variant(ed, "Ok", 2);
            int err_v = rs_find_enum_variant(ed, "Err", 3);
            Type src = a.type;
            unsigned bits = width(scalar(prim));
            bool tgt_uns = uns(scalar(prim));
            uint64_t maxv = bits >= 64 ? UINT64_MAX
                                       : (tgt_uns ? ((UINT64_C(1) << bits) - 1)
                                                  : ((UINT64_C(1) << (bits - 1)) - 1));
            int64_t minv = tgt_uns ? 0 : -(int64_t)(UINT64_C(1) << (bits - 1));
            Wire ok;
            bool src_signed = !uns(src) && src.kind != RS_TY_PTR && !fp(src);
            if (src_signed) {
                ok = cmp(CC_GE, a.w, num(minv));
                /* (int64_t)UINT64_MAX is -1: a 64-bit unsigned target
                 * has no upper bound a signed wire can exceed. */
                if (!(tgt_uns && bits >= 64))
                    ok = op2(OP_AND, ok, cmp(CC_LE, a.w, num((int64_t)maxv)));
            } else if (tgt_uns && bits >= 64) {
                ok = num(1);
            } else {
                ok = cmp(CC_LE, a.w, num((int64_t)maxv));
                if (!tgt_uns && minv != 0) ok = num(1);
            }
            Wire dest = frame(l, t);
            copy_bytes(dest, WIRE_NONE, layout(l, t).size);
            unsigned is_ok = label(), done = label();
            branch(OP_BRNZ, ok, is_ok);
            tag_store(l, dest, t, num(err_v));
            if (err_v >= 0 && ed->variants[err_v].has_payload)
                put(l, dest, layout(l, t).offsets[0],
                    default_value(l, variant_type(&ed->variants[err_v])));
            jump(done);
            mark(is_ok);
            tag_store(l, dest, t, num(ok_v));
            if (ok_v >= 0 && ed->variants[ok_v].has_payload)
                put(l, dest, layout(l, t).offsets[0],
                    convert(l, variant_type(&ed->variants[ok_v]), a));
            mark(done);
            return value(t, dest);
        }
    }
    if (e->u.path.is_call && t.kind == RS_TY_ENUM &&
        RS_STR_EQ(e->u.path.type_name, e->u.path.type_len, "Layout") &&
        RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from_size_align")) {
        for (size_t ai = 0; ai < e->u.path.args.count; ai++)
            (void)expression(l, e->u.path.args.items[ai]);
        const RsEnumDef *ed = &l->mod->enums[t.id];
        int okv = rs_find_enum_variant(ed, "Ok", 2);
        Wire dest = frame(l, t);
        tag_store(l, dest, t, num(okv));
        Type pt = variant_type(&ed->variants[okv]);
        put(l, dest, layout(l, t).offsets[0], default_value(l, pt));
        return value(t, dest);
    }
    if (e->u.path.is_call && t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        l->mod->structs[t.id].field_count == 1 &&
        e->u.path.args.count == 1 && RS_STR_EQ(e->u.path.member, e->u.path.member_len, "from")) {
        Value a = expression(l, e->u.path.args.items[0]);
        return lower_newtype_from(l, t, a, 0);
    }
    if (e->u.path.is_call && e->u.path.args.count == 1 &&
        RS_STR_EQ(e->u.path.member, e->u.path.member_len, "try_from") &&
        t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *red = &l->mod->enums[t.id];
        int ok_v = rs_find_enum_variant(red, "Ok", 2);
        if (ok_v >= 0 && red->variants[ok_v].has_payload &&
            red->variants[ok_v].payload_type == RS_TY_ARRAY) {
            Type at = variant_type(&red->variants[ok_v]);
            Value av = expression(l, e->u.path.args.items[0]);
            Wire arr = frame(l, at);
            unsigned asz = layout(l, at).size;
            if (asz) copy_bytes(arr, WIRE_NONE, asz);
            if (at.len > 0 && at.elem != RS_TY_INFER && av.type.kind == RS_TY_STRUCT &&
                av.type.id >= 0 && (size_t)av.type.id < l->mod->struct_count) {
                const RsStructDef *vsd = &l->mod->structs[av.type.id];
                if (lower_container_name_starts(vsd->name, vsd->name_len, "Vec") &&
                    vsd->template_arg_count >= 1) {
                    Type vet = type(vsd->template_args[0], vsd->template_arg_sids[0]);
                    Type aet = element(l, at);
                    if (vet.kind == aet.kind && vet.id == aet.id) {
                        Wire vh = load(scalar(RS_TY_PTR), av.w, 0);
                        Wire ptr = vec_data_of(l, vh);
                        unsigned esz = layout(l, aet).size;
                        for (size_t ai = 0; ai < at.len; ai++)
                            copy_bytes(offset(arr, (unsigned)(ai * esz)),
                                       indexed(l, ptr, aet, num((int64_t)ai)), esz);
                    }
                }
            }
            Wire dest = frame(l, t);
            tag_store(l, dest, t, num(ok_v));
            put(l, dest, layout(l, t).offsets[0], value(at, arr));
            return value(t, dest);
        }
    }
    if (t.kind != RS_TY_ENUM) {
        bool from_bytes = e->u.path.member_len >= 11 &&
            memcmp(e->u.path.member, "from_", 5) == 0 &&
            memcmp(e->u.path.member + e->u.path.member_len - 6,
                   "_bytes", 6) == 0;
        if (!e->u.path.is_call || !from_bytes ||
            e->u.path.args.count != 1) {
            if (e->u.path.is_call)
                for (size_t i = 0; i < e->u.path.args.count; i++)
                    (void)expression(l, e->u.path.args.items[i]);
            return default_value(l, t);
        }
        Value bytes = expression(l, e->u.path.args.items[0]);
        unsigned n = width(t) / 8;
        bool byte_array = bytes.type.kind == RS_TY_ARRAY && bytes.type.len == n;
        bool byte_slice = bytes.type.kind == RS_TY_SLICE &&
                          bytes.type.elem == RS_TY_U8;
        if (!byte_array && !byte_slice && bytes.type.kind == RS_TY_PTR &&
            bytes.type.id >= 0 &&
            (size_t)bytes.type.id < l->mod->ptr_count) {
            const RsPtrDef *bpd = &l->mod->ptrs[bytes.type.id];
            if (bpd->elem_type == RS_TY_U8 &&
                (bytes.type.len == n || n == 1)) {
                byte_array = true;
            } else if (bpd->elem_type == RS_TY_ARRAY &&
                       bytes.type.len == n) {
                byte_array = true;
                bytes.type = (Type){RS_TY_ARRAY, -1, RS_TY_U8, -1, n};
            }
        }
        if (!byte_array && !byte_slice)
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "expected %u bytes, got type %d/%d length %zu elem %d/%d (fn=%s)",
                                   n, (int)bytes.type.kind, bytes.type.id,
                                   bytes.type.len, (int)bytes.type.elem,
                                   bytes.type.elem_id,
                                   s_cur_fn ? s_cur_fn : "-");
        if (byte_array && bytes.hi != WIRE_NONE) {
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
    if (vid < 0) return default_value(l, t);
    if (!ed->has_any_payload) return value(t, num(vid));
    Wire dest = frame(l, t);
    copy_bytes(dest, WIRE_NONE, layout(l, t).size);
    tag_store(l, dest, t, num(vid));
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
    } else if (e->u.path.is_call &&
               variant_type(v).kind == RS_TY_TUPLE &&
               variant_type(v).id >= 0 &&
               (size_t)variant_type(v).id < l->mod->tuple_count &&
               e->u.path.args.count > 1) {
        /* Multi-field tuple variants (E2(T, T)): the payload is a
         * tuple built from all call arguments. */
        Type pt = variant_type(v);
        const RsTupleDef *td = &l->mod->tuples[pt.id];
        Wire pframe = frame(l, pt);
        Layout pr = layout(l, pt);
        for (size_t i = 0; i < e->u.path.args.count && i < td->count; i++) {
            Type ft = tuple_elem_type(td, i);
            put(l, pframe, (int)pr.offsets[i],
                typed_expr(l, e->u.path.args.items[i], ft));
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

/* Swap two elements of a slice/array in place. */
static void slice_swap_at(Lower *l, Wire base, Type el, Wire i, Wire j) {
    Wire a = indexed(l, base, el, i);
    Wire b = indexed(l, base, el, j);
    Value x = fetch(l, el, a, 0);
    if (record(l, el)) {
        Wire tmp = frame(l, el);
        put(l, tmp, 0, x);
        x.w = tmp;
    }
    put(l, a, 0, fetch(l, el, b, 0));
    put(l, b, 0, x);
}

static void slice_reverse_range(Lower *l, Wire base, Type el, Wire len) {
    if (len == WIRE_NONE) len = num(0);
    Binding i = temporary(l, scalar(RS_TY_USIZE));
    set(l, i, value(scalar(RS_TY_USIZE), num(0)));
    Binding j = temporary(l, scalar(RS_TY_USIZE));
    set(l, j, value(scalar(RS_TY_USIZE), op2(OP_SUB, len, num(1))));
    unsigned loop = label(), done = label();
    mark(loop);
    branch(OP_BRNZ, cmp(CC_GE, get(l, i).w, get(l, j).w), done);
    slice_swap_at(l, base, el, get(l, i).w, get(l, j).w);
    set(l, i, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, i).w, num(1))));
    set(l, j, value(scalar(RS_TY_USIZE), op2(OP_SUB, get(l, j).w, num(1))));
    jump(loop);
    mark(done);
}

/* Stable insertion sort; element order comes from the language's `<`. */
static void slice_sort_range(Lower *l, Wire base, Type el, Wire len) {
    if (len == WIRE_NONE) len = num(0);
    Binding i = temporary(l, scalar(RS_TY_USIZE));
    set(l, i, value(scalar(RS_TY_USIZE), num(1)));
    unsigned outer = label(), odone = label();
    mark(outer);
    branch(OP_BRNZ, cmp(CC_GE, get(l, i).w, len), odone);
    Binding j = temporary(l, scalar(RS_TY_USIZE));
    set(l, j, value(scalar(RS_TY_USIZE), get(l, i).w));
    unsigned inner = label(), idone = label();
    mark(inner);
    branch(OP_BRNZ, cmp(CC_EQ, get(l, j).w, num(0)), idone);
    Wire prev = op2(OP_SUB, get(l, j).w, num(1));
    Value pv = fetch(l, el, indexed(l, base, el, prev), 0);
    Value cv = fetch(l, el, indexed(l, base, el, get(l, j).w), 0);
    Wire less = binary(l, RS_BIN_LT, cv, pv).w;
    branch(OP_BRZ, less, idone);
    slice_swap_at(l, base, el, prev, get(l, j).w);
    set(l, j, value(scalar(RS_TY_USIZE), prev));
    jump(inner);
    mark(idone);
    set(l, i, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, i).w, num(1))));
    jump(outer);
    mark(odone);
}

static Value str_owned_frame(Lower *l, Type rt, Wire ptr, Wire length) {
    Wire dest = frame(l, rt);
    Layout rl = layout(l, rt);
    store(scalar(RS_TY_PTR), dest, (int)rl.offsets[0], ptr);
    if (rl.size >= 16)
        store(scalar(RS_TY_USIZE), dest, (int)rl.offsets[1], length);
    return value(rt, dest);
}

static Value lower_str_extra(Lower *l, const RsExpr *e, Value s, Value *args,
                             bool *handled) {
    const char *name = e->u.method_call.name;
    size_t n = e->u.method_call.name_len;
    size_t ac = e->u.method_call.args.count;
    Type rt = expr_type(e);
    if (ac == 1 && (named(name, n, "find") || named(name, n, "rfind"))) {
        *handled = true;
        Wire nd = WIRE_NONE, nl = num(0);
        str_pattern_bytes(l, e->u.method_call.args.items[0], args[0], &nd, &nl);
        Type p[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_I32) };
        Wire a[5] = { s.w, s.hi, nd, nl,
                      num(named(name, n, "rfind") ? 1 : 0) };
        Wire pos = call(l, true,
                        runtime_cfrt_fn(l, "cf_rust_str_find",
                                        scalar(RS_TY_I64), p, 5),
                        scalar(RS_TY_I64), a, 5);
        const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                                (size_t)rt.id < l->mod->enum_count)
                                   ? &l->mod->enums[rt.id] : NULL;
        if (!red) return default_value(l, rt);
        int sv = rs_find_enum_variant(red, "Some", 4);
        int nv = rs_find_enum_variant(red, "None", 4);
        if (sv < 0 || nv < 0) return default_value(l, rt);
        Wire dest = frame(l, rt);
        Layout rl = layout(l, rt);
        unsigned empty = label(), done = label();
        branch(OP_BRZ, cmp(CC_GE, pos, num(0)), empty);
        tag_store(l, dest, rt, num(sv));
        Type pt = variant_type(&red->variants[sv]);
        put(l, dest, (int)rl.offsets[0],
            convert(l, pt, value(scalar(RS_TY_I64), pos)));
        jump(done);
        mark(empty);
        tag_store(l, dest, rt, num(nv));
        mark(done);
        return value(rt, dest);
    }
    if (ac == 1 &&
        (named(name, n, "match_indices") ||
         named(name, n, "rmatch_indices")) &&
        rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
        (size_t)rt.id < l->mod->struct_count &&
        l->mod->structs[rt.id].iter_def > 0 &&
        l->mod->iters[l->mod->structs[rt.id].iter_def - 1].kind ==
            RS_ITER_MATCH_INDICES) {
        *handled = true;
        const RsExpr *parg = e->u.method_call.args.items[0];
        Value pv = args[0];
        Wire sep = WIRE_NONE, slen = num(0);
        if (parg->type == RS_TY_CHAR || pv.type.kind == RS_TY_CHAR) {
            Wire buf = stack_bytes(l, 4, 1);
            Type ep[2] = { scalar(RS_TY_U32), scalar(RS_TY_PTR) };
            Wire cp = convert(l, scalar(RS_TY_U32), pv).w;
            Wire ea[2] = { cp, buf };
            Wire cnt = call(l, true,
                            runtime_cfrt_fn(l, "cf_rust_char_encode",
                                            scalar(RS_TY_I32), ep, 2),
                            scalar(RS_TY_I32), ea, 2);
            sep = buf;
            slen = convert(l, scalar(RS_TY_USIZE),
                           value(scalar(RS_TY_I32), cnt)).w;
        } else {
            str_ptr_len(l, parg, pv, &sep, &slen);
        }
        Wire dest = frame(l, rt);
        int did = l->mod->structs[rt.id].iter_def - 1;
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
              num((uint64_t)did + 1));
        Wire fl0 = named(name, n, "rmatch_indices")
                       ? num(ITER_FLAG_REV) : num(0);
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, fl0);
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, s.w);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, s.hi);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0,
              named(name, n, "rmatch_indices") ? s.hi : num(0));
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_SECOND), 0, sep);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_MBASE), 0, slen);
        return value(rt, dest);
    }
    if (((ac == 1 && (named(name, n, "split") ||
                      named(name, n, "rsplit") ||
                      named(name, n, "split_terminator") ||
                      named(name, n, "rsplit_terminator") ||
                      named(name, n, "split_inclusive"))) ||
         (ac == 2 && (named(name, n, "splitn") ||
                      named(name, n, "rsplitn"))) ||
         (ac == 0 && named(name, n, "lines"))) &&
        rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
        (size_t)rt.id < l->mod->struct_count &&
        l->mod->structs[rt.id].iter_def > 0 &&
        l->mod->iters[l->mod->structs[rt.id].iter_def - 1].kind ==
            RS_ITER_SPLIT_PAT) {
        *handled = true;
        bool is_lines = named(name, n, "lines");
        bool is_term = named(name, n, "split_terminator") ||
                       named(name, n, "rsplit_terminator");
        bool is_incl = named(name, n, "split_inclusive");
        bool reverse = named(name, n, "rsplit") ||
                       named(name, n, "rsplitn") ||
                       named(name, n, "rsplit_terminator");
        bool limited = named(name, n, "splitn") ||
                       named(name, n, "rsplitn");
        Wire sep = WIRE_NONE, slen = num(0);
        if (is_lines) {
            sep = literal("\n", 1);
            slen = num(1);
        } else {
        size_t parg_i = limited ? 1 : 0;
        const RsExpr *parg = e->u.method_call.args.items[parg_i];
        Value pv = args[parg_i];
        if (parg->type == RS_TY_CHAR || pv.type.kind == RS_TY_CHAR) {
            Wire buf = stack_bytes(l, 4, 1);
            Type ep[2] = { scalar(RS_TY_U32), scalar(RS_TY_PTR) };
            Wire cp = convert(l, scalar(RS_TY_U32), pv).w;
            Wire ea[2] = { cp, buf };
            Wire n = call(l, true,
                          runtime_cfrt_fn(l, "cf_rust_char_encode",
                                          scalar(RS_TY_I32), ep, 2),
                          scalar(RS_TY_I32), ea, 2);
            sep = buf;
            slen = convert(l, scalar(RS_TY_USIZE),
                           value(scalar(RS_TY_I32), n)).w;
        } else {
            str_ptr_len(l, parg, pv, &sep, &slen);
        }
        }
        Wire dest = frame(l, rt);
        int did = l->mod->structs[rt.id].iter_def - 1;
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
              num((uint64_t)did + 1));
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, s.w);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, s.hi);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0,
              reverse ? s.hi : num(0));
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_SECOND), 0, sep);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_MBASE), 0, slen);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_MEND), 0, num(0));
        Wire baseflags = num((reverse ? ITER_FLAG_REV : 0) |
                             (is_term ? ITER_FLAG_TERMINATOR : 0) |
                             (is_incl ? ITER_FLAG_INCLUSIVE : 0) |
                             (is_lines ? ITER_FLAG_LINES : 0));
        if (limited) {
            Value nv = convert(l, scalar(RS_TY_USIZE), args[0]);
            store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LIMIT), 0, nv.w);
            Wire zero_done = mux(cmp(CC_EQ, nv.w, num(0)),
                                 num(ITER_FLAG_DONE), num(0));
            store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0,
                  op2(OP_OR, baseflags, zero_done));
        } else {
            store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LIMIT), 0, num(0));
            store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, baseflags);
        }
        return value(rt, dest);
    }
    if (ac == 0 && (named(name, n, "display") ||
                    named(name, n, "as_path"))) {
        *handled = true;
        return (Value){rt, s.w, s.hi};
    }
    if (ac == 0 && named(name, n, "to_path_buf")) {
        *handled = true;
        return lower_string_from_bytes(l, rt, s.w, s.hi);
    }
    if (ac == 1 && named(name, n, "join")) {
        *handled = true;
        Value av = args[0];
        Wire bd, bl;
        str_ptr_len(l, e->u.method_call.args.items[0], av, &bd, &bl);
        Wire outl = stack_bytes(l, 8, 8);
        Type p[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_PTR) };
        Wire ca[5] = { s.w, s.hi, bd, bl, outl };
        Wire np = call(l, true,
                       runtime_cfrt_fn(l, "cf_rust_path_join",
                                       scalar(RS_TY_PTR), p, 5),
                       scalar(RS_TY_PTR), ca, 5);
        Wire nl = load(scalar(RS_TY_USIZE), outl, 0);
        return lower_string_from_bytes(l, rt, np, nl);
    }
    if (ac == 1 && named(name, n, "with_extension")) {
        *handled = true;
        Value ev = args[0];
        Wire ed, el;
        str_ptr_len(l, e->u.method_call.args.items[0], ev, &ed, &el);
        Wire outl = stack_bytes(l, 8, 8);
        Wire okslot = stack_bytes(l, 4, 4);
        Type p[6] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
        Wire ca[6] = { s.w, s.hi, ed, el, outl, okslot };
        Wire np = call(l, true,
                       runtime_cfrt_fn(l, "cf_rust_path_with_extension",
                                       scalar(RS_TY_PTR), p, 6),
                       scalar(RS_TY_PTR), ca, 6);
        Wire nl = load(scalar(RS_TY_USIZE), outl, 0);
        return lower_string_from_bytes(l, rt, np, nl);
    }
    if (ac == 0 && (named(name, n, "file_name") ||
                    named(name, n, "extension") ||
                    named(name, n, "parent"))) {
        *handled = true;
        int kind = named(name, n, "file_name") ? 0 :
                   named(name, n, "extension") ? 2 : 1;
        Wire out_start = stack_bytes(l, 8, 8);
        Wire out_end = stack_bytes(l, 8, 8);
        Type p[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_I32), scalar(RS_TY_PTR),
                      scalar(RS_TY_PTR) };
        Wire ca[5] = { s.w, s.hi, num(kind), out_start, out_end };
        Wire ok = call(l, true,
                       runtime_cfrt_fn(l, "cf_rust_path_part",
                                       scalar(RS_TY_I32), p, 5),
                       scalar(RS_TY_I32), ca, 5);
        const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                                (size_t)rt.id < l->mod->enum_count)
                                   ? &l->mod->enums[rt.id] : NULL;
        if (!red) return default_value(l, rt);
        int sv = rs_find_enum_variant(red, "Some", 4);
        int nv = rs_find_enum_variant(red, "None", 4);
        if (sv < 0 || nv < 0) return default_value(l, rt);
        Wire dest = frame(l, rt);
        Layout rl = layout(l, rt);
        unsigned empty = label(), done = label();
        branch(OP_BRZ, ok, empty);
        tag_store(l, dest, rt, num(sv));
        {
            Type pt = variant_type(&red->variants[sv]);
            Wire st = load(scalar(RS_TY_USIZE), out_start, 0);
            Wire en = load(scalar(RS_TY_USIZE), out_end, 0);
            put(l, dest, (int)rl.offsets[0],
                (Value){pt, op2(OP_ADD, s.w, st), op2(OP_SUB, en, st)});
        }
        jump(done);
        mark(empty);
        tag_store(l, dest, rt, num(nv));
        mark(done);
        return value(rt, dest);
    }
    if (ac == 0 && (named(name, n, "is_absolute") ||
                    named(name, n, "is_relative") ||
                    named(name, n, "has_root"))) {
        *handled = true;
        bool rel = named(name, n, "is_relative");
        Binding absb = temporary(l, scalar(RS_TY_BOOL));
        set(l, absb, value(scalar(RS_TY_BOOL), num(rel ? 1 : 0)));
        unsigned done = label();
        branch(OP_BRZ, cmp(CC_GT, s.hi, num(0)), done);
        {
            Wire ch = load(scalar(RS_TY_U8), s.w, 0);
            set(l, absb, value(scalar(RS_TY_BOOL),
                               cmp(rel ? CC_NE : CC_EQ, ch, num('/'))));
        }
        mark(done);
        return get(l, absb);
    }
    if (ac == 1 && (named(name, n, "strip_prefix") ||
                    named(name, n, "strip_suffix"))) {
        *handled = true;
        Wire nd = WIRE_NONE, nl = num(0);
        str_pattern_bytes(l, e->u.method_call.args.items[0], args[0], &nd, &nl);
        bool suffix = named(name, n, "strip_suffix");
        Wire enough = cmp(CC_GE, s.hi, nl);
        Wire pos = suffix ? mux(enough, op2(OP_SUB, s.hi, nl), s.hi) : num(0);
        Type p[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_USIZE) };
        Wire a[5] = { s.w, s.hi, nd, nl, pos };
        Wire m = call(l, true,
                      runtime_cfrt_fn(l, "cf_rust_str_matches_at",
                                      scalar(RS_TY_I32), p, 5),
                      scalar(RS_TY_I32), a, 5);
        Wire found = op2(OP_AND, enough, cmp(CC_NE, m, num(0)));
        const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                                (size_t)rt.id < l->mod->enum_count)
                                   ? &l->mod->enums[rt.id] : NULL;
        if (!red) return default_value(l, rt);
        int sv = rs_find_enum_variant(red, "Some", 4);
        int nv = rs_find_enum_variant(red, "None", 4);
        if (sv < 0 || nv < 0) return default_value(l, rt);
        Wire dest = frame(l, rt);
        Layout rl = layout(l, rt);
        unsigned empty = label(), done = label();
        branch(OP_BRZ, found, empty);
        tag_store(l, dest, rt, num(sv));
        Type pt = variant_type(&red->variants[sv]);
        Wire outlen = op2(OP_SUB, s.hi, nl);
        Wire outptr = suffix ? s.w : op2(OP_ADD, s.w, nl);
        put(l, dest, (int)rl.offsets[0], (Value){pt, outptr, outlen});
        jump(done);
        mark(empty);
        tag_store(l, dest, rt, num(nv));
        mark(done);
        return value(rt, dest);
    }
    if (ac == 1 && (named(name, n, "split_once") ||
                    named(name, n, "rsplit_once"))) {
        *handled = true;
        Wire nd = WIRE_NONE, nl = num(0);
        str_pattern_bytes(l, e->u.method_call.args.items[0], args[0], &nd, &nl);
        Type p[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_I32) };
        Wire a[5] = { s.w, s.hi, nd, nl,
                      num(named(name, n, "rsplit_once") ? 1 : 0) };
        Wire pos = call(l, true,
                        runtime_cfrt_fn(l, "cf_rust_str_find",
                                        scalar(RS_TY_I64), p, 5),
                        scalar(RS_TY_I64), a, 5);
        const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                                (size_t)rt.id < l->mod->enum_count)
                                   ? &l->mod->enums[rt.id] : NULL;
        if (!red) return default_value(l, rt);
        int sv = rs_find_enum_variant(red, "Some", 4);
        int nv = rs_find_enum_variant(red, "None", 4);
        if (sv < 0 || nv < 0) return default_value(l, rt);
        Wire dest = frame(l, rt);
        Layout rl = layout(l, rt);
        unsigned empty = label(), done = label();
        branch(OP_BRZ, cmp(CC_GE, pos, num(0)), empty);
        tag_store(l, dest, rt, num(sv));
        {
            Type pt = variant_type(&red->variants[sv]);
            Wire tf = frame(l, pt);
            Layout tl = layout(l, pt);
            Type st0 = scalar(RS_TY_U8), st1 = scalar(RS_TY_U8);
            if (pt.kind == RS_TY_TUPLE && pt.id >= 0 &&
                (size_t)pt.id < l->mod->tuple_count) {
                const RsTupleDef *ptd = &l->mod->tuples[pt.id];
                if (ptd->count >= 2) {
                    st0 = tuple_elem_type(ptd, 0);
                    st1 = tuple_elem_type(ptd, 1);
                }
            }
            Wire upos = convert(l, scalar(RS_TY_USIZE), value(scalar(RS_TY_I64), pos)).w;
            put(l, tf, (int)tl.offsets[0], (Value){st0, s.w, upos});
            Wire rest = op2(OP_SUB, s.hi, op2(OP_ADD, upos, nl));
            put(l, tf, (int)tl.offsets[1],
                (Value){st1, op2(OP_ADD, op2(OP_ADD, s.w, upos), nl), rest});
            put(l, dest, (int)rl.offsets[0], value(pt, tf));
        }
        jump(done);
        mark(empty);
        tag_store(l, dest, rt, num(nv));
        mark(done);
        return value(rt, dest);
    }
    if (ac == 2 && named(name, n, "replace")) {
        *handled = true;
        Wire fd = WIRE_NONE, fl = num(0), td = WIRE_NONE, tl = num(0);
        str_pattern_bytes(l, e->u.method_call.args.items[0], args[0], &fd, &fl);
        str_ptr_len(l, e->u.method_call.args.items[1], args[1], &td, &tl);
        Wire outl = stack_bytes(l, 8, 8);
        Type p[8] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
        Wire a[8] = { s.w, s.hi, fd, fl, td, tl, outl, num(0) };
        Wire res = call(l, true,
                        runtime_cfrt_fn(l, "cf_rust_str_replace",
                                        scalar(RS_TY_PTR), p, 7),
                        scalar(RS_TY_PTR), a, 7);
        (void)a;
        Wire rl9 = load(scalar(RS_TY_USIZE), outl, 0);
        return str_owned_frame(l, rt, res, rl9);
    }
    if (ac == 0 && (named(name, n, "to_uppercase") ||
                    named(name, n, "to_lowercase"))) {
        *handled = true;
        Wire outl = stack_bytes(l, 8, 8);
        Type p[4] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_I32), scalar(RS_TY_PTR) };
        Wire a[4] = { s.w, s.hi,
                      num(named(name, n, "to_uppercase") ? 1 : 0), outl };
        Wire res = call(l, true,
                        runtime_cfrt_fn(l, "cf_rust_str_case",
                                        scalar(RS_TY_PTR), p, 4),
                        scalar(RS_TY_PTR), a, 4);
        Wire rl9 = load(scalar(RS_TY_USIZE), outl, 0);
        return str_owned_frame(l, rt, res, rl9);
    }
    if (ac == 1 &&
        (named(name, n, "trim_start_matches") ||
         named(name, n, "trim_end_matches") ||
         named(name, n, "trim_matches"))) {
        *handled = true;
        Wire pd = WIRE_NONE, pl = num(0);
        str_pattern_bytes(l, e->u.method_call.args.items[0], args[0], &pd, &pl);
        int mode = named(name, n, "trim_start_matches") ? 1 :
                   named(name, n, "trim_end_matches") ? 2 : 0;
        Wire outl = stack_bytes(l, 8, 8);
        Type p[6] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_I32), scalar(RS_TY_PTR) };
        Wire a[6] = { s.w, s.hi, pd, pl, num(mode), outl };
        Wire res = call(l, true,
                        runtime_cfrt_fn(l, "cf_rust_str_trim_pat",
                                        scalar(RS_TY_PTR), p, 6),
                        scalar(RS_TY_PTR), a, 6);
        Wire rl9 = load(scalar(RS_TY_USIZE), outl, 0);
        return (Value){rt, res, rl9};
    }
    if (ac == 1 && named(name, n, "repeat")) {
        *handled = true;
        Wire cnt = convert(l, scalar(RS_TY_USIZE), args[0]).w;
        Wire total = op2(OP_MUL, s.hi, cnt);
        Wire one = num(1);
        Wire allocn = mux(cmp(CC_EQ, total, num(0)), one, op2(OP_ADD, total, one));
        Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                        scalar(RS_TY_PTR), &allocn, 1);
        Binding i = temporary(l, scalar(RS_TY_USIZE));
        set(l, i, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop = label(), done = label();
        mark(loop);
        branch(OP_BRNZ, cmp(CC_GE, get(l, i).w, cnt), done);
        if (s.hi != WIRE_NONE && s.w != WIRE_NONE) {
            Wire dst = op2(OP_ADD, mem, op2(OP_MUL, get(l, i).w, s.hi));
            Wire ma[3] = { dst, s.w, s.hi };
            call(l, true, runtime_alloc_fn("memcpy", 3, true),
                 scalar(RS_TY_PTR), ma, 3);
        }
        set(l, i, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, i).w, num(1))));
        jump(loop);
        mark(done);
        return str_owned_frame(l, rt, mem, total);
    }
    if (ac == 0 && rs_type_is_unresolved(rt.kind)) {
        /* leave to other handlers */
    }
    return unit();
}

static void sort_range_closure(Lower *l, Wire base, Type el, Wire len,
                               int fid, bool by_key);
static int find_fn_idx(const RsModule *mod, const RsExpr *fn_e);

static Value lower_chunk_iter_from(Lower *l, const RsExpr *e, Wire data,
                                   Wire len, const RsExpr *size_arg) {
    Type rt = expr_type(e);
    Wire dest = frame(l, rt);
    int did = l->mod->structs[e->struct_id].iter_def - 1;
    Value sz = convert(l, scalar(RS_TY_USIZE), expression(l, size_arg));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
          num((uint64_t)did + 1));
    store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, data);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, len);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_STATE), 0, sz.w);
    return value(rt, dest);
}

static Value slice_method(Lower *l, const RsExpr *e, Value s, Value *args) {
    const char *name = e->u.method_call.name;
    size_t n = e->u.method_call.name_len;
    Type t = expr_type(e), el = element(l, s.type);
    {
        bool handled = false;
        Value rv = lower_str_extra(l, e, s, args, &handled);
        if (handled) return rv;
    }
    if (!e->u.method_call.args.count &&
        (named(name, n, "as_ref") || named(name, n, "as_mut"))) {
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_SLICE)
            return (Value){rt, s.w, s.hi};
        return s;
    }
    if (named(name, n, "parse") && !e->u.method_call.args.count) {

        /* str::parse::<T>() for integer T: decimal parse with sign
         * and overflow checks, into Result<T, ParseIntError>. */
        if (t.kind == RS_TY_ENUM && t.id >= 0 &&
            (size_t)t.id < l->mod->enum_count) {
            const RsEnumDef *ped = &l->mod->enums[t.id];
            int okv = rs_find_enum_variant(ped, "Ok", 2);
            int errv = rs_find_enum_variant(ped, "Err", 3);
            if (okv >= 0 && errv >= 0 && ped->variants[okv].has_payload) {
                Type pt = variant_type(&ped->variants[okv]);
                bool is_signed = pt.kind >= RS_TY_I8 && pt.kind <= RS_TY_I64;
                bool is_unsigned = pt.kind >= RS_TY_U8 && pt.kind <= RS_TY_USIZE;
                if (pt.kind == RS_TY_F32 || pt.kind == RS_TY_F64) {
                    /* Float parse via libc strtod on a copied,
                     * NUL-terminated buffer; full consumption of the
                     * slice (and at least one char) decides Ok/Err. */
                    Wire bufsz9 = op2(OP_ADD, s.hi, num(1));
                    Wire buf9 = call(l, true, runtime_alloc_fn("malloc", 1, true), scalar(RS_TY_PTR), &bufsz9, 1);
                    Wire endp9 = call(l, true, runtime_alloc_fn("malloc", 1, true), scalar(RS_TY_PTR), (Wire[]){num(8)}, 1);
                    Wire iw9 = call(l, true, runtime_alloc_fn("malloc", 1, true), scalar(RS_TY_PTR), (Wire[]){num(8)}, 1);
                    store(scalar(RS_TY_U64), endp9, 0, num(0));
                    store(scalar(RS_TY_U64), iw9, 0, num(0));
                    {
                        unsigned loop9 = label(), done9 = label();
                        mark(loop9);
                        branch(OP_BRNZ, cmp(CC_GE, load(scalar(RS_TY_U64), iw9, 0), s.hi), done9);
                        {
                            Wire i9 = load(scalar(RS_TY_U64), iw9, 0);
                            Wire b9 = load(scalar(RS_TY_U8), op2(OP_ADD, s.w, i9), 0);
                            store(scalar(RS_TY_U8), op2(OP_ADD, buf9, i9), 0, b9);
                        }
                        store(scalar(RS_TY_U64), iw9, 0, op2(OP_ADD, load(scalar(RS_TY_U64), iw9, 0), num(1)));
                        jump(loop9);
                        mark(done9);
                        store(scalar(RS_TY_U8), op2(OP_ADD, buf9, s.hi), 0, num(0));
                    }
                    Wire sargs9[2] = { buf9, endp9 };
                    Wire dv9 = call(l, true, runtime_alloc_fn("strtod", 2, true), scalar(RS_TY_F64), sargs9, 2);
                    Wire consumed9 = op2(OP_SUB, load(scalar(RS_TY_PTR), endp9, 0), buf9);
                    Wire dest9 = frame(l, t);
                    Layout lr9 = layout(l, t);
                    unsigned iserr9 = label(), end99 = label();
                    branch(OP_BRNZ, cmp(CC_NE, consumed9, s.hi), iserr9);
                    branch(OP_BRZ, consumed9, iserr9);
                    tag_store(l, dest9, t, num(okv));
                    put(l, dest9, (int)lr9.offsets[0], convert(l, pt, value(scalar(RS_TY_F64), dv9)));
                    jump(end99);
                    mark(iserr9);
                    tag_store(l, dest9, t, num(errv));
                    {
                        unsigned esz9 = layout(l, variant_type(&ped->variants[errv])).size;
                        for (unsigned off9 = 0; off9 < esz9; off9 += 8)
                            store(scalar(RS_TY_U64), offset(dest9, (int)lr9.offsets[0] + (int)off9), 0, num(0));
                    }
                    mark(end99);
                    return value(t, dest9);
                }
                if (is_signed || is_unsigned ||
                    pt.kind == RS_TY_ISIZE || pt.kind == RS_TY_USIZE) {
                    unsigned bits = width(pt);
                    uint64_t pos_limit = bits >= 64 ? UINT64_MAX
                        : (is_signed ? ((1ULL << (bits - 1)) - 1)
                                     : ((1ULL << bits) - 1));
                    uint64_t neg_limit = bits >= 64 ? (1ULL << 63)
                        : (1ULL << (bits - 1));
                    /* Heap cells: loop-carried flop slots lag and
                     * do not join across the sign-test branches. */
                    Wire accsz = num(8);
                    Wire accw = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                     scalar(RS_TY_PTR), &accsz, 1);
                    Wire errw = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                     scalar(RS_TY_PTR), &accsz, 1);
                    Wire idxw = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                     scalar(RS_TY_PTR), &accsz, 1);
                    Wire negw = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                     scalar(RS_TY_PTR), &accsz, 1);
                    Wire anyw = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                     scalar(RS_TY_PTR), &accsz, 1);
                    store(scalar(RS_TY_U64), accw, 0, num(0));
                    store(scalar(RS_TY_U64), errw, 0, num(0));
                    store(scalar(RS_TY_U64), idxw, 0, num(0));
                    store(scalar(RS_TY_U64), negw, 0, num(0));
                    store(scalar(RS_TY_U64), anyw, 0, num(0));
                    /* Optional sign byte at position 0. */
                    {
                        unsigned dosign = label(), signok = label();
                        branch(OP_BRNZ, cmp(CC_GE, s.hi, num(1)), dosign);
                        jump(signok);
                        mark(dosign);
                        Wire b0 = load(scalar(RS_TY_U8), s.w, 0);
                        unsigned notminus = label(), notplus = label();
                        branch(OP_BRNZ, cmp(CC_NE, b0, num('-')), notminus);
                        store(scalar(RS_TY_U64), negw, 0, num(1));
                        store(scalar(RS_TY_U64), idxw, 0, num(1));
                        store(scalar(RS_TY_U64), errw, 0,
                              num(is_signed ? 0 : 1));
                        jump(signok);
                        mark(notminus);
                        branch(OP_BRNZ, cmp(CC_NE, b0, num('+')), notplus);
                        store(scalar(RS_TY_U64), idxw, 0, num(1));
                        mark(notplus);
                        mark(signok);
                    }
                    unsigned loop = label(), done = label();
                    mark(loop);
                    branch(OP_BRNZ, cmp(CC_GE, load(scalar(RS_TY_U64), idxw, 0), s.hi), done);
                    {
                        Wire i9 = load(scalar(RS_TY_U64), idxw, 0);
                        Wire byte = load(scalar(RS_TY_U8), op2(OP_ADD, s.w, i9), 0);
                        unsigned digit_ok = label(), bad = label();
                        branch(OP_BRNZ, cmp(CC_LO, byte, num('0')), bad);
                        branch(OP_BRNZ, cmp(CC_HI, byte, num('9')), bad);
                        jump(digit_ok);
                        mark(bad);
                        store(scalar(RS_TY_U64), errw, 0, num(1));
                        jump(done);
                        mark(digit_ok);
                        Wire digit = op2(OP_SUB, byte, num('0'));
                        Wire accv = load(scalar(RS_TY_U64), accw, 0);
                        Wire limitv = mux(load(scalar(RS_TY_U64), negw, 0), num(neg_limit), num(pos_limit));
                        Wire over = cmp(CC_HI, accv,
                                        op2(OP_UDIV, op2(OP_SUB, limitv, digit), num(10)));
                        store(scalar(RS_TY_U64), errw, 0,
                              op2(OP_OR, load(scalar(RS_TY_U64), errw, 0), over));
                        store(scalar(RS_TY_U64), accw, 0,
                              op2(OP_ADD, op2(OP_MUL, accv, num(10)), digit));
                        store(scalar(RS_TY_U64), anyw, 0, num(1));
                    }
                    store(scalar(RS_TY_U64), idxw, 0,
                          op2(OP_ADD, load(scalar(RS_TY_U64), idxw, 0), num(1)));
                    jump(loop);
                    mark(done);
                    Wire dest = frame(l, t);
                    Layout lr = layout(l, t);
                    unsigned iserr = label(), end9 = label();
                    branch(OP_BRNZ, cmp(CC_NE, load(scalar(RS_TY_U64), errw, 0), num(0)), iserr);
                    branch(OP_BRZ, load(scalar(RS_TY_U64), anyw, 0), iserr);
                    tag_store(l, dest, t, num(okv));
                    {
                        Wire accv = load(scalar(RS_TY_U64), accw, 0);
                        Wire signed9 = mux(load(scalar(RS_TY_U64), negw, 0), op2(OP_SUB, num(0), accv), accv);
                        put(l, dest, (int)lr.offsets[0],
                            convert(l, pt, value(scalar(RS_TY_U64), signed9)));
                    }
                    jump(end9);
                    mark(iserr);
                    tag_store(l, dest, t, num(errv));
                    {
                        unsigned esz9 = layout(l, variant_type(&ped->variants[errv])).size;
                        for (unsigned off9 = 0; off9 < esz9; off9 += 8)
                            store(scalar(RS_TY_U64), offset(dest, (int)lr.offsets[0] + (int)off9), 0, num(0));
                    }
                    mark(end9);
                    return value(t, dest);
                }
            }
        }
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
        return default_value(l, t);
    }
    if (named(name, n, "concat") && !e->u.method_call.args.count) {
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
        return default_value(l, t);
    }
    if (named(name, n, "join") && e->u.method_call.args.count == 1) {
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
        return default_value(l, t);
    }
    if (named(name, n, "partition_point") && e->u.method_call.args.count == 1) {
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
        return value(scalar(RS_TY_USIZE), num(0));
    }
    if ((named(name, n, "to_vec") || named(name, n, "to_owned")) &&
        !e->u.method_call.args.count && t.kind == RS_TY_STRUCT &&
        t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
        l->mod->structs[t.id].template_arg_count >= 1) {
        Type et = type(l->mod->structs[t.id].template_args[0],
                       l->mod->structs[t.id].template_arg_sids[0]);
        Type vet;
        if (lower_vec_info(l, t, &vet)) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            Wire dest = frame(l, t);
            vec_init_field(l, dest, et, s.hi);
            Binding idx = temporary(l, scalar(RS_TY_USIZE));
            set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
            unsigned loop = label(), done = label();
            mark(loop);
            branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, s.hi), done);
            Value iv = fetch(l, et, indexed(l, s.w, et, get(l, idx).w), 0);
            vec_push_field(l, dest, et, iv);
            set(l, idx, value(scalar(RS_TY_USIZE),
                              op2(OP_ADD, get(l, idx).w, num(1))));
            jump(loop);
            mark(done);
            return value(t, dest);
        }
        unsigned esz = layout(l, et).size;
        if (!esz) esz = 1;
        Wire bytes = op2(OP_MUL, s.hi, num(esz));
        Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                        scalar(RS_TY_PTR), &bytes, 1);
        Binding idx = temporary(l, scalar(RS_TY_USIZE));
        set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop = label(), done = label();
        mark(loop);
        branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, s.hi), done);
        Wire src = indexed(l, s.w, et, get(l, idx).w);
        Wire dst = indexed(l, mem, et, get(l, idx).w);
        if (record(l, et)) copy_bytes(dst, src, layout(l, et).size);
        else put(l, dst, 0, fetch(l, et, src, 0));
        set(l, idx, value(scalar(RS_TY_USIZE),
                          op2(OP_ADD, get(l, idx).w, num(1))));
        jump(loop);
        mark(done);
        Wire dest = frame(l, t);
        store(scalar(RS_TY_PTR), dest, 0, mem);
        if (t.id >= 0 && (size_t)t.id < l->mod->struct_count && l->mod->structs[t.id].field_count >= 2)
            store(scalar(RS_TY_USIZE), dest, 8, bytes);
        return value(t, dest);
    }
    if ((named(name, n, "to_string") || named(name, n, "into_owned") ||
         named(name, n, "to_owned")) &&
        !e->u.method_call.args.count &&
        t.kind == RS_TY_STRUCT && el.kind == RS_TY_U8 &&
        !(t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
          l->mod->structs[t.id].template_arg_count >= 1)) {
        /* String carries no length: std code (strlen) expects the bytes to
         * be NUL-terminated, so allocate one extra byte. */
        Wire bytes = op2(OP_ADD, s.hi, num(1));
        Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                        scalar(RS_TY_PTR), &bytes, 1);
        Binding idx = temporary(l, scalar(RS_TY_USIZE));
        set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop = label(), done = label();
        mark(loop);
        branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, s.hi), done);
        Wire src = indexed(l, s.w, el, get(l, idx).w);
        Wire dst = indexed(l, mem, el, get(l, idx).w);
        put(l, dst, 0, fetch(l, el, src, 0));
        set(l, idx, value(scalar(RS_TY_USIZE),
                          op2(OP_ADD, get(l, idx).w, num(1))));
        jump(loop);
        mark(done);
        Wire term = indexed(l, mem, el, s.hi);
        put(l, term, 0, value(el, num(0)));
        Wire dest = frame(l, t);
        store(scalar(RS_TY_PTR), dest, 0, mem);
        store(scalar(RS_TY_USIZE), dest, 8, s.hi);
        return value(t, dest);
    }
    if (named(name, n, "try_into") && !e->u.method_call.args.count &&
        t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[t.id];
        int ok = rs_find_enum_variant(ed, "Ok", 2);
        if (ok >= 0 && ed->variants[ok].has_payload) {
            Wire dest = frame(l, t);
            tag_store(l, dest, t, num(ok));
            Type pt = variant_type(&ed->variants[ok]);
            put(l, dest, layout(l, t).offsets[0], (Value){pt, s.w, s.hi});
            return value(t, dest);
        }
        return value(t, num(0));
    }
    if (named(name, n, "try_into") && !e->u.method_call.args.count &&
        t.kind == RS_TY_SLICE)
        return s;
    if ((named(name, n, "unwrap") || named(name, n, "expect")) &&
        t.kind == RS_TY_SLICE)
        return s;
    if (named(name, n, "len") || named(name, n, "count"))
        return value(t, s.hi);
    if (named(name, n, "is_empty")) return value(t, cmp(CC_EQ, s.hi, num(0)));
    if (named(name, n, "to_string_lossy") && !e->u.method_call.args.count)
        return (Value){t, s.w, s.hi};
    if (named(name, n, "to_str") && !e->u.method_call.args.count &&
        t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *red = &l->mod->enums[t.id];
        int sv = rs_find_enum_variant(red, "Some", 4);
        int nv = rs_find_enum_variant(red, "None", 4);
        if (sv >= 0 && nv >= 0 && red->variants[sv].has_payload) {
            Wire dest = frame(l, t);
            Layout rl = layout(l, t);
            tag_store(l, dest, t, num(sv));
            Type pt = variant_type(&red->variants[sv]);
            put(l, dest, (int)rl.offsets[0], (Value){pt, s.w, s.hi});
            return value(t, dest);
        }
        return default_value(l, t);
    }
    if (named(name, n, "to_os_string") && !e->u.method_call.args.count &&
        t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        lower_struct_is_string_like(&l->mod->structs[t.id]))
        return lower_string_from_bytes(l, t, s.w, s.hi);
    if (!e->u.method_call.args.count &&
        (named(name, n, "exists") || named(name, n, "is_file") ||
         named(name, n, "is_dir"))) {
        int kind = named(name, n, "is_file") ? 1 :
                   named(name, n, "is_dir") ? 2 : 0;
        Type p[3] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                      scalar(RS_TY_I32) };
        Wire a[3] = { s.w, s.hi, num(kind) };
        Wire ex = call(l, true,
                       runtime_cfrt_fn(l, "cf_rust_path_exists",
                                       scalar(RS_TY_I32), p, 3),
                       scalar(RS_TY_I32), a, 3);
        return value(scalar(RS_TY_BOOL), cmp(CC_NE, ex, num(0)));
    }
    if (named(name, n, "split_whitespace") && !e->u.method_call.args.count) {
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
            (size_t)rt.id < l->mod->struct_count) {
            int did = l->mod->structs[rt.id].iter_def - 1;
            Wire dest = frame(l, rt);
            store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
            store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
                  num((uint64_t)did + 1));
            store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, s.w);
            store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, s.hi);
            store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
            return value(rt, dest);
        }
        return default_value(l, rt);
    }
    /* Mutating methods cannot be identity, so they run before the
     * same-type shortcut below (which would otherwise return the receiver). */
    if (!e->u.method_call.args.count && named(name, n, "reverse")) {
        slice_reverse_range(l, s.w, el, s.hi);
        return unit();
    }
    if (!e->u.method_call.args.count &&
        (named(name, n, "sort") || named(name, n, "sort_unstable"))) {
        slice_sort_range(l, s.w, el, s.hi);
        return unit();
    }
    if (named(name, n, "swap") && e->u.method_call.args.count == 2) {
        slice_swap_at(l, s.w, el, args[0].w, args[1].w);
        return unit();
    }
    if (e->u.method_call.args.count == 1 &&
        (named(name, n, "sort_by") || named(name, n, "sort_unstable_by") ||
         named(name, n, "sort_by_key") || named(name, n, "sort_unstable_by_key"))) {
        int fid = find_fn_idx(l->mod, e->u.method_call.args.items[0]);
        bool by_key = named(name, n, "sort_by_key") ||
                      named(name, n, "sort_unstable_by_key");
        sort_range_closure(l, s.w, el, s.hi, fid, by_key);
        return unit();
    }
    if (named(name, n, "collect") && !e->u.method_call.args.count &&
        t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        const RsStructDef *tsd = &l->mod->structs[t.id];
        bool handle_container =
            lower_container_name_starts(tsd->name, tsd->name_len, "Vec") ||
            lower_container_name_starts(tsd->name, tsd->name_len, "VecDeque") ||
            lower_struct_is_string_like(tsd);
        if (!handle_container) return default_value(l, t);
        Type vet;
        if (lower_vec_info(l, t, &vet)) {
            Wire dest = frame(l, t);
            vec_init_field(l, dest, el, s.hi);
            Binding idx = temporary(l, scalar(RS_TY_USIZE));
            set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
            unsigned loop = label(), done = label();
            mark(loop);
            branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, s.hi), done);
            Value iv = fetch(l, el, indexed(l, s.w, el, get(l, idx).w), 0);
            vec_push_field(l, dest, el, iv);
            set(l, idx, value(scalar(RS_TY_USIZE),
                              op2(OP_ADD, get(l, idx).w, num(1))));
            jump(loop);
            mark(done);
            return value(t, dest);
        }
        unsigned esz = layout(l, el).size;
        if (!esz) esz = 1;
        Wire bytes = op2(OP_MUL, s.hi, num(esz));
        Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                        scalar(RS_TY_PTR), &bytes, 1);
        Binding idx = temporary(l, scalar(RS_TY_USIZE));
        set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop = label(), done = label();
        mark(loop);
        branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, s.hi), done);
        Wire src = indexed(l, s.w, el, get(l, idx).w);
        Wire dst = indexed(l, mem, el, get(l, idx).w);
        if (record(l, el)) copy_bytes(dst, src, layout(l, el).size);
        else put(l, dst, 0, fetch(l, el, src, 0));
        set(l, idx, value(scalar(RS_TY_USIZE),
                          op2(OP_ADD, get(l, idx).w, num(1))));
        jump(loop);
        mark(done);
        Wire dest = frame(l, t);
        store(scalar(RS_TY_PTR), dest, 0, mem);
        return value(t, dest);
    }
    if (named(name, n, "size_hint") && !e->u.method_call.args.count &&
        t.kind == RS_TY_TUPLE && t.id >= 0 &&
        (size_t)t.id < l->mod->tuple_count) {
        const RsTupleDef *td = &l->mod->tuples[t.id];
        Wire dest = frame(l, t);
        Layout rl = layout(l, t);
        put(l, dest, rl.offsets[0], value(scalar(RS_TY_USIZE), s.hi));
        if (td->count >= 2 && td->types[1] == RS_TY_ENUM &&
            td->struct_ids[1] >= 0 &&
            (size_t)td->struct_ids[1] < l->mod->enum_count) {
            const RsEnumDef *oed = &l->mod->enums[td->struct_ids[1]];
            int some = rs_find_enum_variant(oed, "Some", 4);
            if (some >= 0) {
                Type ot = type(td->types[1], td->struct_ids[1]);
                Wire od = frame(l, ot);
                tag_store(l, od, ot, num(some));
                put(l, od, layout(l, ot).offsets[0],
                    value(scalar(RS_TY_USIZE), s.hi));
                put(l, dest, rl.offsets[1], value(ot, od));
            }
        }
        return value(t, dest);
    }
    if (named(name, n, "with_state_ids") || named(name, n, "with_pattern_ids")) {
        if (record(l, t)) {
            Wire dest = frame(l, t);
            copy_bytes(dest, WIRE_NONE, layout(l, t).size);
            return value(t, dest);
        }
        return value(t, num(0));
    }
    if (named(name, n, "is_char_boundary") && e->u.method_call.args.count == 1) {
        Wire i = args[0].w;
        Wire in_range = cmp(CC_LE, i, s.hi);
        Wire safe = mux(in_range, i, num(0));
        Wire byte = load(scalar(RS_TY_U8), op2(OP_ADD, s.w, safe), 0);
        Wire cont = cmp(CC_EQ, op2(OP_AND, byte, num(0xC0)), num(0x80));
        Wire edge = op2(OP_OR, cmp(CC_EQ, i, num(0)), cmp(CC_EQ, i, s.hi));
        Wire ok = op2(OP_OR, edge, op1(OP_LNOT, cont));
        return value(t, mux(in_range, ok, num(0)));
    }
    if (named(name, n, "rev") && !e->u.method_call.args.count &&
        t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        l->mod->structs[t.id].iter_def > 0) {
        int did = l->mod->structs[t.id].iter_def - 1;
        Wire dest = frame(l, t);
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0,
              num(ITER_FLAG_REV));
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
              num((uint64_t)did + 1));
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, s.w);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, s.hi);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
        return value(t, dest);
    }
    if (named(name, n, "map") && t.kind == RS_TY_SLICE)
        return (Value){t, s.w, s.hi};
    if (named(name, n, "iter") || named(name, n, "iter_mut") ||
        named(name, n, "into_iter") || named(name, n, "peekable") ||
        named(name, n, "drain") ||
        named(name, n, "copied") || named(name, n, "cloned") ||
        named(name, n, "as_bytes") || named(name, n, "as_bytes_mut") ||
        named(name, n, "as_str"))
        return s;
    if ((named(name, n, "get_unchecked") ||
         named(name, n, "get_unchecked_mut")) &&
        e->u.method_call.args.count == 1) {
        Wire idx = args[0].w;
        return value(t, indexed(l, s.w, el, idx));
    }
    if (t.kind == RS_TY_SLICE && s.type.kind == RS_TY_SLICE &&
        t.id == s.type.id)
        return s;
    if ((named(name, n, "get") || named(name, n, "get_mut")) &&
        e->u.method_call.args.count == 1 && t.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &l->mod->enums[t.id];
        int none_v = rs_find_enum_variant(ed, "None", 4);
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        Wire dest = frame(l, t);
        unsigned done = label();
        const RsExpr *garg = e->u.method_call.args.items[0];
        if (garg && garg->kind == RS_EXPR_RANGE) {
            Value lo = garg->u.range_expr.lo
                ? convert(l, scalar(RS_TY_USIZE), expression(l, garg->u.range_expr.lo))
                : value(scalar(RS_TY_USIZE), num(0));
            Value hi = garg->u.range_expr.hi
                ? convert(l, scalar(RS_TY_USIZE), expression(l, garg->u.range_expr.hi))
                : value(scalar(RS_TY_USIZE), s.hi);
            Wire ok = op2(OP_AND, cmp(CC_LE, lo.w, hi.w), cmp(CC_LE, hi.w, s.hi));
            tag_store(l, dest, t, num(none_v));
            branch(OP_BRZ, ok, done);
            tag_store(l, dest, t, num(some_v));
            Type pt = variant_type(&ed->variants[some_v]);
            unsigned esz = layout(l, el).size;
            Wire addr = op2(OP_ADD, s.w, esz == 1 ? lo.w : op2(OP_MUL, lo.w, num(esz)));
            Value sv = (Value){pt, addr, op2(OP_SUB, hi.w, lo.w)};
            put(l, dest, layout(l, t).offsets[0], sv);
            mark(done);
            return value(t, dest);
        }
        tag_store(l, dest, t, num(none_v));
        branch(OP_BRNZ, cmp(CC_HS, args[0].w, s.hi), done);
        tag_store(l, dest, t, num(some_v));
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
    if (!e->u.method_call.args.count &&
        (named(name, n, "split_first") || named(name, n, "split_first_mut") ||
         named(name, n, "split_last") || named(name, n, "split_last_mut")) &&
        t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count) {
        bool last8 = named(name, n, "split_last") ||
                     named(name, n, "split_last_mut");
        const RsEnumDef *sed = &l->mod->enums[t.id];
        int some8 = rs_find_enum_variant(sed, "Some", 4);
        int none8 = rs_find_enum_variant(sed, "None", 4);
        if (some8 >= 0 && none8 >= 0 && sed->variants[some8].has_payload) {
            Wire dest = frame(l, t);
            Layout orl = layout(l, t);
            tag_store(l, dest, t, num(none8));
            unsigned done8 = label();
            branch(OP_BRZ, cmp(CC_NE, s.hi, num(0)), done8);
            tag_store(l, dest, t, num(some8));
            Type pt = variant_type(&sed->variants[some8]);
            if (pt.kind == RS_TY_TUPLE && pt.id >= 0 &&
                (size_t)pt.id < l->mod->tuple_count &&
                l->mod->tuples[pt.id].count >= 2) {
                const RsTupleDef *ptd = &l->mod->tuples[pt.id];
                Layout ptl = layout(l, pt);
                int poff = (int)orl.offsets[0];
                Type st0 = tuple_elem_type(ptd, 0);
                Type st1 = tuple_elem_type(ptd, 1);
                Wire idx = last8 ? op2(OP_SUB, s.hi, num(1)) : num(0);
                Wire eaddr = indexed(l, s.w, el, idx);
                put(l, dest, poff + (int)ptl.offsets[0], value(st0, eaddr));
                Wire raddr = last8 ? s.w : indexed(l, s.w, el, num(1));
                put(l, dest, poff + (int)ptl.offsets[1],
                    (Value){st1, raddr, op2(OP_SUB, s.hi, num(1))});
            }
            mark(done8);
            return value(t, dest);
        }
    }
    if (t.kind == RS_TY_PTR) return value(t, s.w);

    bool last = named(name, n, "last");
    if (t.kind != RS_TY_ENUM) {
        Wire ptr = last ? indexed(l, s.w, el, op2(OP_SUB, s.hi, num(1))) : s.w;
        return fetch(l, el, ptr, 0);
    }
    const RsEnumDef *ed = &l->mod->enums[t.id];
    Wire dest = frame(l, t);
    unsigned done = label();
    tag_store(l, dest, t, num(rs_find_enum_variant(ed, "None", 4)));
    branch(OP_BRZ, s.hi, done);
    int some_v = rs_find_enum_variant(ed, "Some", 4);
    tag_store(l, dest, t, num(some_v));
    Wire ptr = last ? indexed(l, s.w, el, op2(OP_SUB, s.hi, num(1))) : s.w;
    Value pv = fetch(l, el, ptr, 0);
    if (some_v >= 0 && ed->variants[some_v].has_payload) {
        Type pt = variant_type(&ed->variants[some_v]);
        if (pt.kind == RS_TY_PTR && pt.id >= 0 &&
            (size_t)pt.id < l->mod->ptr_count) {
            const RsPtrDef *ppd = &l->mod->ptrs[pt.id];
            if (ppd->elem_type == el.kind &&
                (ppd->elem_struct_id == el.id ||
                 (el.kind != RS_TY_STRUCT && el.kind != RS_TY_ENUM)))
                pv = value(pt, ptr);
        }
    }
    put(l, dest, layout(l, t).offsets[0], pv);
    mark(done);
    return value(t, dest);
}

/* Pick the overload of `<type>__<method>` whose parameters fit the actual
 * receiver and arguments. A type can implement several traits with the same
 * method name (AnyComponent::update and Component::update, for example), and
 * the unsuffixed name is only the first definition parsed. */
static const RsFn *lower_find_method_for_args(Lower *l, const char *tname,
                                             size_t tlen, const char *mname,
                                             size_t mlen, Value recv,
                                             const RsExprList *args) {
    const RsFn *best = NULL;
    int best_score = -1;
    for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
        const RsFn *cf = &l->mod->fns[fi];
        if (cf->type_param_count > 0 || cf->param_count != args->count + 1)
            continue;
        if (cf->name_len < tlen + 2 + mlen) continue;
        if (memcmp(cf->name, tname, tlen) != 0 ||
            cf->name[tlen] != '_' || cf->name[tlen + 1] != '_')
            continue;
        if (memcmp(cf->name + cf->name_len - mlen, mname, mlen) != 0)
            continue;
        const RsParam *p0 = &cf->params[0];
        if (!lower_types_compatible(l->mod, p0->type, p0->struct_id,
                                    recv.type.kind, recv.type.id, 0))
            continue;
        bool ok = true;
        int score = 1;
        for (size_t ai = 0; ai < args->count; ai++) {
            const RsExpr *arg = args->items[ai];
            const RsParam *pm = &cf->params[ai + 1];
            if (!arg || !lower_types_compatible(l->mod, pm->type, pm->struct_id,
                                               arg->type, arg->struct_id, 0)) {
                ok = false;
                break;
            }
            score++;
        }
        if (ok && score > best_score) {
            best = cf;
            best_score = score;
        }
    }
    return best;
}

static Value iter_method(Lower *l, const RsExpr *e, Value recv, const RsExprList *args);

static Value dyn_method(Lower *l, const RsExpr *e, Value recv,
                        const RsExprList *arg_exprs) {
    size_t argc = arg_exprs->count;

    const RsDynDef *dd = &l->mod->dyns[recv.type.id];
    const char *mname = e->u.method_call.name;
    size_t mlen = e->u.method_call.name_len;
    Type ret = expr_type(e);


    bool hidden = indirect_result(l, ret);
    Wire dest = hidden ? frame(l, ret) : WIRE_NONE;
    Binding result = (ret.kind == RS_TY_VOID || hidden) ? (Binding){0} : temporary(l, ret);

    unsigned end = label();
    size_t matched = 0;

    bool any_component =
        RS_STR_SUFFIX(dd->trait_name, dd->trait_len, "AnyComponent");
    if (any_component) {
        for (size_t si = 0; si < l->mod->struct_count; si++) {
            const RsStructDef *sd = &l->mod->structs[si];
            if (!sd->name || !sd->name_len || sd->name_len + 2 + mlen >= 1000)
                continue;
            const RsFn *fn = lower_find_method_for_args(
                l, sd->name, sd->name_len, mname, mlen, recv, arg_exprs);
            if (!fn) continue;
            matched++;
            unsigned next = label();
            branch(OP_BRNZ,
                   cmp(CC_NE, recv.hi,
                       num(lower_type_hash(sd->name, sd->name_len))), next);
            Wire argv[MAX_CALL_ARGS];
            unsigned n = 0;
            if (hidden) argv[n++] = dest;
            argv[n++] = recv.w;
            for (size_t j = 0; j < argc; j++) {
                const RsParam *p = &fn->params[j + 1];
                Type pt = param_type(p);
                Value v;
                if (named(mname, mlen, "update") && j == 0) {
                    Value av = expression(l, arg_exprs->items[j]);
                    Wire raw = load(scalar(RS_TY_PTR), av.w, 0);
                    v = value(scalar(RS_TY_PTR), raw);
                } else {
                    v = typed_expr(l, arg_exprs->items[j], pt);
                }
                if (p->is_ref && !record(l, pt) && pt.kind != RS_TY_SLICE) {
                    const RsExpr *ae = arg_exprs->items[j];
                    bool direct_ref = false;
                    if (!(named(mname, mlen, "update") && j == 0) &&
                        ae && ae->type == RS_TY_PTR && ae->struct_id >= 0 &&
                        (size_t)ae->struct_id < l->mod->ptr_count) {
                        direct_ref = ref_pointee_matches(
                            l, pt, type(ae->type, ae->struct_id));
                    }
                    if (direct_ref) {
                        argv[n++] = v.w;
                    } else {
                        Wire tmp = frame(l, pt);
                        put(l, tmp, 0, v);
                        argv[n++] = tmp;
                    }
                } else {
                    argv[n++] = v.w;
                    if (pair(pt)) argv[n++] = v.hi;
                }
            }
            Wire w = call_resolved(l, (int)(fn - l->mod->fns),
                                   hidden ? scalar(RS_TY_VOID) : ret, argv, n);
            if (ret.kind != RS_TY_VOID && !hidden)
                set(l, result, value(ret, fp(ret) ? w : narrow(ret, w)));
            branch(OP_JMP, WIRE_NONE, end);
            mark(next);
        }
        if (matched == 0) {
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
            return zero_value(l, ret);
        }
        mark(end);
        if (hidden) return fetch(l, ret, dest, 0);
        if (ret.kind == RS_TY_VOID) return unit();
        return get(l, result);
    }

    for (size_t i = 0; i < l->mod->trait_impl_count; i++) {
        const RsTraitImpl *ti = &l->mod->trait_impls[i];
        if (!lower_dyn_impl_matches(l, dd, ti, 0))
            continue;
        bool same_trait = lower_trait_name_eq(ti->trait_name, ti->trait_len,
                                              dd->trait_name, dd->trait_len);
        bool declares = same_trait;
        if (!declares) {
            int ttid = rs_find_trait(l->mod, ti->trait_name, ti->trait_len);
            if (ttid >= 0 && (size_t)ttid < l->mod->trait_count) {
                const RsTraitDef *ttd = &l->mod->traits[ttid];
                for (size_t mi = 0; mi < ttd->method_count; mi++) {
                    if (rs_slice_eq(ttd->methods[mi].name, ttd->methods[mi].name_len, mname, mlen)) {
                        declares = true;
                        break;
                    }
                }
            }
            /* Default trait methods may not be listed in the trait
             * def's method table; existence of the concrete
             * Type__method fn (checked below) also qualifies. */
        }
        char mangled[1024];
        size_t tlen = ti->type_len < 800 ? ti->type_len : 800;
        size_t nlen = mlen < 160 ? mlen : 160;
        memcpy(mangled, ti->type_name, tlen);
        mangled[tlen] = '_';
        mangled[tlen + 1] = '_';
        memcpy(mangled + tlen + 2, mname, nlen);
        const RsFn *fn = NULL;
        for (size_t k = 0; k < l->mod->fn_count; k++) {
            if (l->mod->fns[k].type_param_count == 0 &&
            l->mod->fns[k].name_len == tlen + 2 + nlen &&
                memcmp(l->mod->fns[k].name, mangled, tlen + 2 + nlen) == 0) {
                bool bad9 = false;

                for (size_t pi9 = 0; pi9 < l->mod->fns[k].param_count; pi9++)

                    if (rs_type_is_unresolved(l->mod->fns[k].params[pi9].type)) bad9 = true;

                if (!bad9) {

                    fn = &l->mod->fns[k];

                    break;

                }
            }

            }


        /* Prefer a concrete (non-template) exact or instantiated

         * copy; generic templates have no lowered core. */


        for (size_t k = 0; k < l->mod->fn_count && !fn; k++) {

            const RsFn *cf9 = &l->mod->fns[k];


            if (cf9->type_param_count == 0 &&

                cf9->name_len > tlen + 2 + nlen &&

                memcmp(cf9->name, mangled, tlen + 2 + nlen) == 0 &&

                cf9->name[tlen + 2 + nlen] == '_' &&

                cf9->name[tlen + 2 + nlen + 1] == '_')

                fn = cf9;

        }


        for (size_t k = 0; k < l->mod->fn_count && !fn; k++) {

            if (l->mod->fns[k].name_len == tlen + 2 + nlen &&

                memcmp(l->mod->fns[k].name, mangled, tlen + 2 + nlen) == 0)

                fn = &l->mod->fns[k];

        }



        if (!fn) continue;
        /* A supertrait impl's concrete type may have an inherent (or
         * unrelated impl) method with the same name; only accept it when
         * that trait actually declares the method. */
        if (!declares) continue;
        /* Skip candidates whose parameter types cannot accept the
         * actual arguments (same-named methods on unrelated types
         * reached through supertrait impls); converting would die. */
        {
            bool incompatible = false;
            for (size_t j = 0; j < argc && !incompatible; j++) {
                if (j + 1 >= fn->param_count) {
                    incompatible = true;
                    break;
                }
                Type pt9 = param_type(&fn->params[j + 1]);
                Type at9 = expr_type(arg_exprs->items[j]);
                if (!lower_types_compatible(l->mod, pt9.kind, pt9.id,
                                            at9.kind, at9.id, 0))
                    incompatible = true;
            }
            if (incompatible) continue;
        }
        matched++;
        unsigned next = label();
        branch(OP_BRNZ,
               cmp(CC_NE, recv.hi,
                   num(lower_type_hash(ti->type_name, ti->type_len))), next);

        Wire argv[MAX_CALL_ARGS];
        unsigned n = 0;
        if (hidden) argv[n++] = dest;
        argv[n++] = recv.w;
        for (size_t j = 0; j < argc; j++) {
            const RsParam *ap = &fn->params[j + 1];
            Type pt = param_type(ap);
            const RsExpr *ae = arg_exprs->items[j];
            bool direct_ref = false;
            if (ap->is_ref) {
                if (!record(l, pt) && pt.kind != RS_TY_SLICE) {
                    if (ae && ae->kind == RS_EXPR_BORROW)
                        direct_ref = true;
                    else if (ae && ae->type == RS_TY_PTR &&
                             ae->struct_id >= 0 &&
                             (size_t)ae->struct_id < l->mod->ptr_count &&
                             ref_pointee_matches(l, pt,
                                 type(ae->type, ae->struct_id)))
                        direct_ref = true;
                    else if (ae && ae->kind == RS_EXPR_VAR &&
                             ae->binding < l->count &&
                             ref_pointee_matches(
                                 l, pt, l->locals[ae->binding].value.type))
                        direct_ref = true;
                } else if (record(l, pt) && ae && ae->type == RS_TY_PTR) {
                    direct_ref = true;
                } else if (pt.kind == RS_TY_ARRAY && ae &&
                           ae->type == RS_TY_ARRAY) {
                    direct_ref = true;
                }
            }
            Value v = direct_ref ? expression(l, ae) : typed_expr(l, ae, pt);
            if (ap->is_ref && !record(l, pt)) {
                if (pt.kind == RS_TY_SLICE && pair(pt)) {
                    argv[n++] = v.w;
                    argv[n++] = v.hi;
                } else if (direct_ref) {
                    argv[n++] = v.w;
                } else {
                    /* By-ref params (e.g. &'static str stored as SLICE)
                     * expect a pointer to the value frame, like invoke:
                     * passing the pair by value makes the callee fetch
                     * the pair from the string bytes. */
                    Wire tmp = frame(l, pt);
                    put(l, tmp, 0, v);
                    argv[n++] = tmp;
                }
            } else {
                argv[n++] = v.w;
                if (pair(pt)) argv[n++] = v.hi;
            }
        }
        Wire w = call_resolved(l, (int)(fn - l->mod->fns),
                      hidden ? scalar(RS_TY_VOID) : ret, argv, n);
        if (ret.kind != RS_TY_VOID && !hidden) {
            set(l, result, value(ret, fp(ret) ? w : narrow(ret, w)));
        }
        branch(OP_JMP, WIRE_NONE, end);
        mark(next);
    }
    {
        /* Synthetic iterator types have no trait_impl record: their
         * Iterator methods live in iter_method keyed by iter_def.
         * When the dyn trait is Iterator, branch on the concrete
         * type hash (recv.hi) to each iter struct and consume it
         * through iter_method on the concrete receiver. */
        const char *seg9 = dd->trait_name;
        size_t sl9 = dd->trait_len;
        for (size_t k9 = 0; k9 + 1 < sl9; k9++) {
            if (seg9[k9] == '_' && seg9[k9 + 1] == '_') {
                seg9 += k9 + 2;
                sl9 -= k9 + 2;
                k9 = 0;
            }
        }
        bool is_iter9 = RS_STR_EQ(seg9, sl9, "Iterator");
        bool consumer9 =
            (RS_STR_EQ(mname, mlen, "next")) ||
            (RS_STR_EQ(mname, mlen, "next_back")) ||
            (RS_STR_EQ(mname, mlen, "len")) ||
            (RS_STR_EQ(mname, mlen, "count")) ||
            (RS_STR_EQ(mname, mlen, "last")) ||
            ((RS_STR_EQ(mname, mlen, "min") ||
                           RS_STR_EQ(mname, mlen, "max") ||
                           RS_STR_EQ(mname, mlen, "sum") ||
                           RS_STR_EQ(mname, mlen, "nth"))) ||
            (RS_STR_EQ(mname, mlen, "product")) ||
            (RS_STR_EQ(mname, mlen, "fold")) ||
            (RS_STR_EQ(mname, mlen, "find"));
        if (is_iter9 && consumer9) {
            /* The checker leaves dyn method returns unresolved
             * (assoc Item not substituted), so convert() to ret
             * would zero the value. Derive the concrete return
             * type from the first candidate iter def instead. */
            Type dynret9 = ret;
            if (rs_type_is_unresolved(ret.kind)) {
                for (size_t si9 = 0; si9 < l->mod->struct_count; si9++) {
                    const RsStructDef *sd0 = &l->mod->structs[si9];
                    if (!sd0->name || sd0->iter_def <= 0) continue;
                    const RsIterDef *rd0 = &l->mod->iters[sd0->iter_def - 1];
                    if ((RS_STR_EQ(mname, mlen, "next")) ||
                        (RS_STR_EQ(mname, mlen, "next_back")) ||
                        (RS_STR_EQ(mname, mlen, "last")) ||
                        ((RS_STR_EQ(mname, mlen, "min") ||
                                       RS_STR_EQ(mname, mlen, "max") ||
                                       RS_STR_EQ(mname, mlen, "nth"))))
                        dynret9 = type(RS_TY_ENUM, rd0->option_enum);
                    else if (RS_STR_EQ(mname, mlen, "count"))
                        dynret9 = scalar(RS_TY_USIZE);
                    else if (RS_STR_EQ(mname, mlen, "len"))
                        dynret9 = scalar(RS_TY_USIZE);
                    else if (RS_STR_EQ(mname, mlen, "sum"))
                        dynret9 = type(rd0->item_type, rd0->item_sid);
                    else if (RS_STR_EQ(mname, mlen, "product"))
                        dynret9 = type(rd0->item_type, rd0->item_sid);
                    break;
                }
                if (!rs_type_is_unresolved(dynret9.kind) &&
                    dynret9.kind != RS_TY_VOID)
                    result = temporary(l, dynret9);
            }
            for (size_t si9 = 0; si9 < l->mod->struct_count; si9++) {
                const RsStructDef *sd9 = &l->mod->structs[si9];
                if (!sd9->name || sd9->iter_def <= 0) continue;
                unsigned next9 = label();
                branch(OP_BRNZ,
                       cmp(CC_NE, recv.hi,
                           num(lower_type_hash(sd9->name, sd9->name_len))), next9);
                Value conc9 = value(type(RS_TY_STRUCT, (int)si9), recv.w);
                Value r9;
                if (RS_STR_EQ(mname, mlen, "len")) {
                    Wire ilen9 = load(scalar(RS_TY_USIZE),
                                      offset(recv.w, ITER_OFF_LEN), 0);
                    Wire ipos9 = load(scalar(RS_TY_USIZE),
                                      offset(recv.w, ITER_OFF_POS), 0);
                    Wire rem9 = op2(OP_SUB, ilen9, ipos9);
                    rem9 = mux(cmp(CC_LT, rem9, num(0)), num(0), rem9);
                    r9 = value(scalar(RS_TY_USIZE), rem9);
                } else {
                    r9 = iter_method(l, e, conc9, arg_exprs);
                }

                matched++;
                if (hidden) {
                    put(l, dest, 0, convert(l, ret, r9));
                } else if (ret.kind != RS_TY_VOID) {
                    set(l, result,
                        convert(l, rs_type_is_unresolved(ret.kind) ? dynret9 : ret, r9));
                }
                branch(OP_JMP, WIRE_NONE, end);
                mark(next9);
            }
        }
    }
    if (matched == 0) {
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
        return zero_value(l, ret);
    }
    fail(l, e->span.line);
    mark(end);
    if (hidden) return fetch(l, ret, dest, 0);
    if (ret.kind == RS_TY_VOID) return unit();
    return get(l, result);
}

static int find_fn_idx(const RsModule *mod, const RsExpr *fn_e) {
    if (!fn_e || fn_e->kind != RS_EXPR_VAR) return -1;
    return rs_find_fn_index_ex(mod, fn_e->u.var.name, fn_e->u.var.len,
                               true, true);
}

static int find_local_binding(Lower *l, const char *name, size_t len) {
    for (unsigned i = l->count; i > 0; i--) {
        if (rs_slice_eq(l->local_names[i - 1], l->local_name_lens[i - 1], name, len))
            return (int)(i - 1);
    }
    return -1;
}

/* Call a normal function or an inline closure. Parse-time closures append
 * their captured variables as trailing parameters, so forward the current
 * lexical bindings for those parameters at the call site. */
static Value call_fn_value(Lower *l, int fid, Type ret, Wire *argv, unsigned n) {

    const RsFn *fn = &l->mod->fns[fid];
    if (rs_type_is_unresolved(ret.kind) &&
        !rs_type_is_unresolved(fn->ret_type))
        ret = fn_ret_type(fn);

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
        Binding *bp = &l->locals[li];
        Value v = convert(l, t, get(l, *bp));
        if (p->is_ref && !record(l, t) && !pair(t)) {
            /* Mutable capture: pass the local's own address (spilling it
             * to a frame first if needed) so writes are visible. */
            if (!bp->memory) {
                Wire mem = frame(l, t);
                put(l, mem, 0, v);
                bp->value = value(t, mem);
                bp->memory = true;
                bp->slots = false;
            }
            v.w = bp->value.w;
            v.hi = WIRE_NONE;
        } else if (p->is_ref && !record(l, t) && t.kind != RS_TY_SLICE) {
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
    Wire w = call_resolved(l, fid, hidden ? scalar(RS_TY_VOID) : ret, full, fnargs);
    if (hidden) return fetch(l, ret, dest, 0);
    if (ret.kind == RS_TY_VOID) return unit();
    {
        Type frt = fn_ret_type(fn);
        if (frt.kind != ret.kind || frt.id != ret.id) {
            /* Transmuted signatures (e.g. extern fn returning a
             * payload-free enum called as returning u32): convert
             * through the callee's real return type. */
            Value rv = record(l, frt) ? fetch(l, frt, w, 0)
                                      : value(frt, fp(frt) ? w : narrow(frt, w));
            return convert(l, ret, rv);
        }
    }
    if (ret.kind == RS_TY_ENUM && ret.id >= 0 &&
        (size_t)ret.id < l->mod->enum_count &&
        enum_niche_info(l->mod, &l->mod->enums[ret.id],
                        NULL, NULL, NULL)) {
        Wire fr9 = frame(l, ret);
        store(scalar(RS_TY_PTR), fr9, 0, w);
        return value(ret, fr9);
    }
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
            if (rs_slice_eq(fn->name, fn->name_len, arg->u.var.name, arg->u.var.len)) {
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
        if (fn->params[i].is_ref && !record(l, at) && at.kind != RS_TY_SLICE) {
            Wire tmp = frame(l, at);
            put(l, tmp, 0, av);
            argv[n++] = tmp;
        } else {
            argv[n++] = av.w;
            if (pair(at)) argv[n++] = av.hi;
        }
    }
    Type pret = fn_ret_type(fn);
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

static bool lower_slice_view(Lower *l, Value v, Type *st_out,
                             Wire *data, Wire *len, Type *et_out) {
    Type t = v.type;
    if (t.kind == RS_TY_SLICE && t.id >= 0 &&
        (size_t)t.id < l->mod->slice_count) {
        if (st_out) *st_out = t;
        if (data) *data = v.w;
        if (len) *len = v.hi;
        if (et_out) *et_out = element(l, t);
        return true;
    }
    if (t.kind == RS_TY_ARRAY) {
        Type et = element(l, t);
        int slid = rs_intern_slice(l->mod, et.kind, et.id, false);
        Type st = type(RS_TY_SLICE, slid);
        if (et_out) *et_out = et;
        if (st_out) *st_out = st;
        if (data) *data = v.w;
        if (len) *len = num((int64_t)t.len);
        return true;
    }
    if (t.kind == RS_TY_PTR && t.id >= 0 &&
        (size_t)t.id < l->mod->ptr_count) {
        const RsPtrDef *pd = &l->mod->ptrs[t.id];
        if (pd->elem_type == RS_TY_PTR && pd->elem_struct_id >= 0 &&
            (size_t)pd->elem_struct_id < l->mod->ptr_count) {
            /* &&[T]: thin pointer to the fat-pair storage. */
            const RsPtrDef *pd2 = &l->mod->ptrs[pd->elem_struct_id];
            if (pd2->elem_type == RS_TY_SLICE && pd2->elem_struct_id >= 0 &&
                (size_t)pd2->elem_struct_id < l->mod->slice_count) {
                Type st = type(RS_TY_SLICE, pd2->elem_struct_id);
                if (st_out) *st_out = st;
                if (data) *data = load(scalar(RS_TY_PTR), v.w, 0);
                if (len) *len = load(scalar(RS_TY_USIZE), v.w, 8);
                if (et_out) *et_out = element(l, st);
                return true;
            }
        }
        if (pd->elem_type == RS_TY_SLICE && pd->elem_struct_id >= 0 &&
            (size_t)pd->elem_struct_id < l->mod->slice_count) {
            Type st = type(RS_TY_SLICE, pd->elem_struct_id);
            if (st_out) *st_out = st;
            if (data) *data = v.w;
            if (len) *len = v.hi != WIRE_NONE ? v.hi : num(0);
            if (et_out) *et_out = element(l, st);
            return true;
        }
        if (pd->elem_type == RS_TY_ARRAY) {
            Type et = pd->arr_elem_type != RS_TY_INFER && pd->arr_elem_type != RS_TY_VOID
                          ? type(pd->arr_elem_type, pd->arr_elem_sid)
                          : element(l, t);
            int slid = rs_intern_slice(l->mod, et.kind, et.id, pd->is_mut);
            if (slid >= 0 && (size_t)slid < l->mod->slice_count) {
                if (st_out) *st_out = type(RS_TY_SLICE, slid);
                if (et_out) *et_out = et;
                if (data) *data = v.w;
                if (len) *len = v.hi != WIRE_NONE ? v.hi
                                                  : num((int64_t)(pd->arr_len ? pd->arr_len : v.type.len));
                return true;
            }
            return false;
        }
        /* A `&str` is a u8 pointer carrying its length when it comes from a
         * literal or another fat value; view it as a byte slice so string
         * methods (to_string, patterns, as_str) go through the slice
         * lowering instead of the generic pointer fallback. */
        if (pd->elem_type == RS_TY_U8 && v.hi != WIRE_NONE) {
            int slid = rs_intern_slice(l->mod, RS_TY_U8, -1, false);
            if (slid >= 0 && (size_t)slid < l->mod->slice_count) {
                Type st = type(RS_TY_SLICE, slid);
                if (st_out) *st_out = st;
                if (data) *data = v.w;
                if (len) *len = v.hi;
                if (et_out) *et_out = element(l, st);
                return true;
            }
        }
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        Type vet;
        if (lower_vec_info(l, t, &vet)) {
            int slid = rs_intern_slice(l->mod, vet.kind, vet.id, false);
            if (slid >= 0 && (size_t)slid < l->mod->slice_count) {
                if (st_out) *st_out = type(RS_TY_SLICE, slid);
                if (data) *data = vec_data_field(l, v.w);
                if (len) *len = vec_len_field(l, v.w);
                if (et_out) *et_out = vet;
                return true;
            }
        }
        const RsStructDef *ssd = &l->mod->structs[t.id];
        if (lower_container_name_starts(ssd->name, ssd->name_len, "Vec") ||
            lower_container_name_starts(ssd->name, ssd->name_len, "VecDeque")) {
            /* Template Vec (element type lost in copies): still a
             * slice view; callers substitute the element type from
             * the other operand. */
            int slid = rs_intern_slice(l->mod, RS_TY_INFER, -1, false);
            if (slid >= 0 && (size_t)slid < l->mod->slice_count) {
                if (st_out) *st_out = type(RS_TY_SLICE, slid);
                if (data) *data = vec_data_field(l, v.w);
                if (len) *len = vec_len_field(l, v.w);
                if (et_out) *et_out = type(RS_TY_INFER, -1);
                return true;
            }
        }
        if (lower_struct_is_string_like(ssd)) {
            int slid = rs_intern_slice(l->mod, RS_TY_U8, -1, false);
            if (slid >= 0 && (size_t)slid < l->mod->slice_count) {
                Wire ptr = load(scalar(RS_TY_PTR), v.w, 0);
                Wire slen = load(scalar(RS_TY_USIZE), v.w, 8);
                if (st_out) *st_out = type(RS_TY_SLICE, slid);
                if (data) *data = ptr;
                if (len) *len = slen;
                if (et_out) *et_out = type(RS_TY_U8, -1);
                return true;
            }
        }
    }
    Type base = t;
    if (t.kind == RS_TY_PTR && t.id >= 0 &&
        (size_t)t.id < l->mod->ptr_count &&
        l->mod->ptrs[t.id].elem_type == RS_TY_STRUCT &&
        l->mod->ptrs[t.id].elem_struct_id >= 0) {
        base = type(RS_TY_STRUCT, l->mod->ptrs[t.id].elem_struct_id);
    }
    if (base.kind == RS_TY_STRUCT && base.id >= 0 &&
        (size_t)base.id < l->mod->struct_count) {
        const RsStructDef *sd = &l->mod->structs[base.id];
        /* Thin &String/&Vec: the pointee frame holds the same fields
         * as the owned value, so the slice view loads through v.w. */
        if (t.kind == RS_TY_PTR) {
            Type vet2;
            if (lower_vec_info(l, base, &vet2)) {
                int slid = rs_intern_slice(l->mod, vet2.kind, vet2.id, false);
                if (slid >= 0 && (size_t)slid < l->mod->slice_count) {
                    if (st_out) *st_out = type(RS_TY_SLICE, slid);
                    if (data) *data = vec_data_field(l, v.w);
                    if (len) *len = vec_len_field(l, v.w);
                    if (et_out) *et_out = vet2;
                    return true;
                }
            }
            if (lower_container_name_starts(sd->name, sd->name_len, "Vec") ||
                lower_container_name_starts(sd->name, sd->name_len, "VecDeque")) {
                int slid = rs_intern_slice(l->mod, RS_TY_INFER, -1, false);
                if (slid >= 0 && (size_t)slid < l->mod->slice_count) {
                    if (st_out) *st_out = type(RS_TY_SLICE, slid);
                    if (data) *data = vec_data_field(l, v.w);
                    if (len) *len = vec_len_field(l, v.w);
                    if (et_out) *et_out = type(RS_TY_INFER, -1);
                    return true;
                }
            }
            if (lower_struct_is_string_like(sd)) {
                int slid = rs_intern_slice(l->mod, RS_TY_U8, -1, false);
                if (slid >= 0 && (size_t)slid < l->mod->slice_count) {
                    if (st_out) *st_out = type(RS_TY_SLICE, slid);
                    if (data) *data = load(scalar(RS_TY_PTR), v.w, 0);
                    if (len) *len = load(scalar(RS_TY_USIZE), v.w, 8);
                    if (et_out) *et_out = type(RS_TY_U8, -1);
                    return true;
                }
            }
        }
        bool wrapper =
            lower_container_name_starts(sd->name, sd->name_len, "Box") ||
            lower_container_name_starts(sd->name, sd->name_len, "Arc") ||
            lower_container_name_starts(sd->name, sd->name_len, "Rc");
        if (!wrapper || sd->template_arg_count < 1) return false;
        RsTypeKind ity = sd->template_args[0];
        int isid = sd->template_arg_sids[0];
        if (ity == RS_TY_SLICE && isid >= 0 &&
            (size_t)isid < l->mod->slice_count) {
            /* The fat pair lives inline in the wrapper frame:
             * word 0 = data pointer, word 1 = length. */
            Type st = type(RS_TY_SLICE, isid);
            if (st_out) *st_out = st;
            if (data) *data = load(scalar(RS_TY_PTR), v.w, 0);
            if (len) *len = load(scalar(RS_TY_USIZE), v.w, 8);
            if (et_out) *et_out = element(l, st);
            return true;
        }
        if (ity == RS_TY_ARRAY) {
            Type et = type(sd->template_arg_elem_types[0],
                           sd->template_arg_elem_sids[0]);
            size_t alen = sd->template_arg_array_lens[0];
            int slid = rs_intern_slice(l->mod, et.kind, et.id, false);
            Type st = type(RS_TY_SLICE, slid);
            Wire bh = load(scalar(RS_TY_PTR), v.w, 0);
            if (st_out) *st_out = st;
            if (data) *data = bh;
            if (len) *len = num((int64_t)alen);
            if (et_out) *et_out = et;
            return true;
        }
    }
    return false;
}

static Value iter_slice_from_def(Lower *l, Value s, int def_id);
/* A Vec receiver whose element type stayed a placeholder (Vec<_>
 * closure capture): recover the element type from the method
 * argument so container lowering can proceed instead of bailing. */
static bool vec_placeholder_elem(Lower *l, const RsExpr *e,
                                 const RsExprList *list, Type st, Type *et_out) {
    if (st.kind != RS_TY_STRUCT || st.id < 0 ||
        (size_t)st.id >= l->mod->struct_count)
        return false;
    const RsStructDef *sd = &l->mod->structs[st.id];
    if (!(lower_container_name_starts(sd->name, sd->name_len, "Vec") ||
          lower_container_name_starts(sd->name, sd->name_len, "VecDeque")))
        return false;
    /* Placeholder element: template-form Vec (no args at all, from
     * generic copies) or an instance with an unresolved argument. */
    if (sd->template_arg_count >= 1 &&
        !rs_type_is_unresolved(sd->template_args[0]))
        return false;
    const char *mn = e->u.method_call.name;
    size_t ml = e->u.method_call.name_len;
    if (list->count == 0 &&
        (named(mn, ml, "len") || named(mn, ml, "count") ||
         named(mn, ml, "capacity") || named(mn, ml, "is_empty") ||
         named(mn, ml, "clear") || named(mn, ml, "pop") ||
         named(mn, ml, "pop_back"))) {
        /* Element-independent (or default-element) zero-arg methods. */
        *et_out = scalar(RS_TY_I64);
        return true;
    }
    if (list->count == 1 &&
        (named(mn, ml, "push") || named(mn, ml, "push_back"))) {
        Type at = expr_type(list->items[0]);
        *et_out = rs_type_is_unresolved(at.kind) ? scalar(RS_TY_I64) : at;
        return true;
    }
    if (list->count == 1 &&
        (named(mn, ml, "extend") || named(mn, ml, "extend_from_slice"))) {
        Type st2 = expr_type(list->items[0]);
        Type vet;
        if (lower_vec_info(l, st2, &vet)) {
            *et_out = vet;
            return true;
        }
        if (st2.kind == RS_TY_SLICE || st2.kind == RS_TY_ARRAY) {
            *et_out = element(l, st2);
            return true;
        }
        *et_out = scalar(RS_TY_I64);
        return true;
    }
    return false;
}

static void sort_range_closure(Lower *l, Wire base, Type el, Wire len,
                               int fid, bool by_key) {
    if (len == WIRE_NONE) len = num(0);
    if (fid < 0) return;
    const RsFn *cf = &l->mod->fns[fid];
    Type fret = type(cf->ret_type, cf->ret_struct_id);
    Binding i = temporary(l, scalar(RS_TY_USIZE));
    set(l, i, value(scalar(RS_TY_USIZE), num(1)));
    unsigned outer = label(), odone = label();
    mark(outer);
    branch(OP_BRNZ, cmp(CC_GE, get(l, i).w, len), odone);
    Binding j = temporary(l, scalar(RS_TY_USIZE));
    set(l, j, value(scalar(RS_TY_USIZE), get(l, i).w));
    unsigned inner = label(), idone = label();
    mark(inner);
    branch(OP_BRNZ, cmp(CC_EQ, get(l, j).w, num(0)), idone);
    Wire prev = op2(OP_SUB, get(l, j).w, num(1));
    Value pv = fetch(l, el, indexed(l, base, el, prev), 0);
    Value cv = fetch(l, el, indexed(l, base, el, get(l, j).w), 0);
    Wire swapw;
    if (by_key) {
        Wire a1[2]; unsigned n1 = 0;
        a1[n1++] = pv.w; if (pair(el)) a1[n1++] = pv.hi;
        Value kp = call_fn_value(l, fid, fret, a1, n1);
        Wire a2[2]; unsigned n2 = 0;
        a2[n2++] = cv.w; if (pair(el)) a2[n2++] = cv.hi;
        Value kc = call_fn_value(l, fid, fret, a2, n2);
        swapw = binary(l, RS_BIN_LT, kc, kp).w;
    } else {
        Wire ac[4]; unsigned n = 0;
        ac[n++] = pv.w; if (pair(el)) ac[n++] = pv.hi;
        ac[n++] = cv.w; if (pair(el)) ac[n++] = cv.hi;
        Value ord = call_fn_value(l, fid, fret, ac, n);
        int greater_v = 2;
        if (ord.type.kind == RS_TY_ENUM && ord.type.id >= 0 &&
            (size_t)ord.type.id < l->mod->enum_count) {
            const RsEnumDef *oed = &l->mod->enums[ord.type.id];
            int gv = rs_find_enum_variant(oed, "Greater", 7);
            if (gv >= 0) greater_v = gv;
        }
        swapw = cmp(CC_EQ, tag(l, ord), num(greater_v));
    }
    unsigned keep = label();
    branch(OP_BRZ, swapw, keep);
    {
        Wire pa = indexed(l, base, el, prev);
        Wire pb = indexed(l, base, el, get(l, j).w);
        Value x = fetch(l, el, pa, 0);
        if (record(l, el)) {
            Wire tmp = frame(l, el);
            put(l, tmp, 0, x);
            x.w = tmp;
        }
        put(l, pa, 0, fetch(l, el, pb, 0));
        put(l, pb, 0, x);
        set(l, j, value(scalar(RS_TY_USIZE), prev));
        jump(inner);
    }
    mark(keep);
    mark(idone);
    set(l, i, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, i).w, num(1))));
    jump(outer);
    mark(odone);
}

static Value vec_method(Lower *l, const RsExpr *e, Value a,
                        const RsExprList *list, bool *handled) {
    *handled = false;
    Type et;
    if (!lower_vec_info(l, a.type, &et)) {
        /* `&Vec<T>` shares the Vec layout: the pointer value is the address
         * of the Vec, so the struct method lowering applies unchanged. */
        if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
            (size_t)a.type.id < l->mod->ptr_count) {
            const RsPtrDef *pd = &l->mod->ptrs[a.type.id];
            if (pd->elem_type != RS_TY_STRUCT || pd->elem_struct_id < 0 ||
                (size_t)pd->elem_struct_id >= l->mod->struct_count ||
                (!lower_vec_info(l, type(RS_TY_STRUCT, pd->elem_struct_id), &et) &&
                 !vec_placeholder_elem(l, e, list, type(RS_TY_STRUCT, pd->elem_struct_id), &et)))
                return unit();
        } else if (!vec_placeholder_elem(l, e, list, a.type, &et)) {
            return unit();
        }
    }
    const char *name = e->u.method_call.name;
    size_t nl = e->u.method_call.name_len;
    Type rt = expr_type(e);
    unsigned esz = layout(l, et).size;
    if (!esz) esz = 1;
    Wire field = a.w;

    if (list->count == 1 &&
        (named(name, nl, "connect") || named(name, nl, "join"))) {
        /* Exact-size build: pass 1 sums element lengths plus
         * separators, pass 2 copies bytes into one allocation. */
        *handled = true;
        Value sepv = expression(l, list->items[0]);
        Wire sdata, slen;
        str_ptr_len(l, list->items[0], sepv, &sdata, &slen);
        Wire vlen = vec_len_field(l, field);
        Wire vdata = vec_data_field(l, field);
        /* Element (data, len) extraction shape. */
        enum { CJ_STR, CJ_SLICE, CJ_BYTE } cjkind = CJ_STR;
        Type cjet = et;
        if (et.kind == RS_TY_U8) {
            cjkind = CJ_BYTE;
        } else if (et.kind == RS_TY_SLICE) {
            cjkind = CJ_SLICE;
        } else if (et.kind == RS_TY_PTR && et.id >= 0 &&
                   (size_t)et.id < l->mod->ptr_count) {
            const RsPtrDef *cpd = &l->mod->ptrs[et.id];
            cjet = type(cpd->elem_type, cpd->elem_struct_id);
            cjkind = cjet.kind == RS_TY_SLICE ? CJ_SLICE : CJ_STR;
        }
        Binding idx9 = temporary(l, scalar(RS_TY_USIZE));
        Binding tot9 = temporary(l, scalar(RS_TY_USIZE));
        set(l, idx9, value(scalar(RS_TY_USIZE), num(0)));
        set(l, tot9, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop1 = label(), done1 = label();
        mark(loop1);
        branch(OP_BRNZ, cmp(CC_GE, get(l, idx9).w, vlen), done1);
        {
            Wire i1 = get(l, idx9).w;
            Wire edata1, elen1;
            if (cjkind == CJ_BYTE) {
                edata1 = indexed(l, vdata, cjet, i1);
                elen1 = num(1);
            } else if (cjkind == CJ_SLICE) {
                Value ev1 = fetch(l, cjet, indexed(l, vdata, cjet, i1), 0);
                edata1 = ev1.w;
                elen1 = ev1.hi;
            } else {
                Value ev1 = fetch(l, cjet, indexed(l, vdata, cjet, i1), 0);
                edata1 = load(scalar(RS_TY_PTR), ev1.w, 0);
                elen1 = load(scalar(RS_TY_USIZE), ev1.w, 8);
            }
            (void)edata1;
            Wire nt1 = op2(OP_ADD, get(l, tot9).w, elen1);
            nt1 = op2(OP_ADD, nt1, mux(cmp(CC_EQ, i1, num(0)), num(0), slen));
            set(l, tot9, value(scalar(RS_TY_USIZE), nt1));
            set(l, idx9, value(scalar(RS_TY_USIZE), op2(OP_ADD, i1, num(1))));
        }
        jump(loop1);
        mark(done1);
        Wire total9 = get(l, tot9).w;
        Wire alloc9 = op2(OP_ADD, total9, num(1));
        Wire buf9 = call(l, true, runtime_alloc_fn("malloc", 1, true),
                         scalar(RS_TY_PTR), &alloc9, 1);
        store(scalar(RS_TY_U8), op2(OP_ADD, buf9, total9), 0, num(0));
        Binding pos9 = temporary(l, scalar(RS_TY_USIZE));
        set(l, pos9, value(scalar(RS_TY_USIZE), num(0)));
        set(l, idx9, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop2 = label(), done2 = label();
        mark(loop2);
        branch(OP_BRNZ, cmp(CC_GE, get(l, idx9).w, vlen), done2);
        {
            Wire i2 = get(l, idx9).w;
            Wire edata2, elen2;
            if (cjkind == CJ_BYTE) {
                edata2 = indexed(l, vdata, cjet, i2);
                elen2 = num(1);
            } else if (cjkind == CJ_SLICE) {
                Value ev2 = fetch(l, cjet, indexed(l, vdata, cjet, i2), 0);
                edata2 = ev2.w;
                elen2 = ev2.hi;
            } else {
                Value ev2 = fetch(l, cjet, indexed(l, vdata, cjet, i2), 0);
                edata2 = load(scalar(RS_TY_PTR), ev2.w, 0);
                elen2 = load(scalar(RS_TY_USIZE), ev2.w, 8);
            }
            Wire cur2 = get(l, pos9).w;
            /* Branch-free separator: zero-length memcpy for i == 0. */
            Wire seplen2 = mux(cmp(CC_EQ, i2, num(0)), num(0), slen);
            Wire sargs2[3] = { op2(OP_ADD, buf9, cur2), sdata, seplen2 };
            (void)call(l, true, runtime_alloc_fn("memcpy", 3, true),
                       scalar(RS_TY_PTR), sargs2, 3);
            cur2 = op2(OP_ADD, cur2, seplen2);
            Wire cargs2[3] = { op2(OP_ADD, buf9, cur2), edata2, elen2 };
            (void)call(l, true, runtime_alloc_fn("memcpy", 3, true),
                       scalar(RS_TY_PTR), cargs2, 3);
            cur2 = op2(OP_ADD, cur2, elen2);
            set(l, pos9, value(scalar(RS_TY_USIZE), cur2));
            set(l, idx9, value(scalar(RS_TY_USIZE), op2(OP_ADD, i2, num(1))));
        }
        jump(loop2);
        mark(done2);
        Wire dest9 = frame(l, rt);
        store(scalar(RS_TY_PTR), dest9, 0, buf9);
        store(scalar(RS_TY_USIZE), dest9, 8, total9);
        return value(rt, dest9);
    }

    if (!list->count && (named(name, nl, "len") || named(name, nl, "count"))) {
        *handled = true;
        return value(scalar(RS_TY_USIZE), vec_len_field(l, field));
    }
    if (!list->count && named(name, nl, "capacity")) {
        *handled = true;
        return value(scalar(RS_TY_USIZE), vec_cap_field(l, field));
    }
    if (!list->count && named(name, nl, "is_empty")) {
        *handled = true;
        Wire len = vec_len_field(l, field);
        return value(scalar(RS_TY_BOOL), cmp(CC_EQ, len, num(0)));
    }
    if (!list->count &&
        (named(name, nl, "as_slice") || named(name, nl, "as_slice_mut") ||
         named(name, nl, "as_mut_slice") || named(name, nl, "as_ref") ||
         named(name, nl, "as_mut") || named(name, nl, "iter") ||
         named(name, nl, "iter_mut") || named(name, nl, "into_iter") ||
         named(name, nl, "drain"))) {
        *handled = true;
        Wire data = vec_data_field(l, field);
        Wire len = vec_len_field(l, field);
            if (rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
            (size_t)rt.id < l->mod->struct_count &&
            l->mod->structs[rt.id].iter_def > 0) {
            Value pair = {rt, data, len};
            return iter_slice_from_def(l, pair,
                                       l->mod->structs[rt.id].iter_def - 1);
        }
        return (Value){rt, data, len};
    }
    if (!list->count && (named(name, nl, "as_ptr") || named(name, nl, "as_mut_ptr"))) {
        *handled = true;
        return value(rt, vec_data_field(l, field));
    }
    if (!list->count && named(name, nl, "clear")) {
        *handled = true;
        Wire args[1] = { field };
        (void)vec_cfrt_call(l, "cf_vec_clear", scalar(RS_TY_VOID), args, 1);
        return unit();
    }
    if (!list->count && (named(name, nl, "pop") || named(name, nl, "pop_back"))) {
        *handled = true;
        const RsEnumDef *ed = &l->mod->enums[rt.id];
        int none_v = rs_find_enum_variant(ed, "None", 4);
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        Type out_t = scalar(RS_TY_I64);
        if (some_v >= 0 && ed->variants[some_v].has_payload)
            out_t = variant_type(&ed->variants[some_v]);
        Wire out = frame(l, out_t);
        Wire ok = vec_pop_field(l, field, out);
        Wire dest = frame(l, rt);
        tag_store(l, dest, rt, num(none_v));
        unsigned done = label();
        branch(OP_BRZ, ok, done);
        tag_store(l, dest, rt, num(some_v));
        if (some_v >= 0 && ed->variants[some_v].has_payload)
            put(l, dest, layout(l, rt).offsets[0], fetch(l, et, out, 0));
        mark(done);
        return value(rt, dest);
    }
    if (list->count == 1 &&
        (named(name, nl, "push") || named(name, nl, "push_back"))) {
        *handled = true;
        Value v = typed_expr(l, list->items[0], et);
        vec_push_field(l, field, et, v);
        return unit();
    }
    if (list->count == 1 &&
        (named(name, nl, "get") || named(name, nl, "get_mut"))) {
        *handled = true;
        Wire idxv = convert(l, scalar(RS_TY_USIZE), expression(l, list->items[0])).w;
        Wire len = vec_len_field(l, field);
        Wire ok = cmp(CC_LO, idxv, len);
        Wire args[2] = { field, idxv };
        Wire ptr = vec_cfrt_call(l, "cf_vec_get", scalar(RS_TY_PTR), args, 2);
        return vec_option_ptr(l, rt, ok, ptr);
    }
    if (list->count == 1 &&
        (named(name, nl, "get_unchecked") || named(name, nl, "get_unchecked_mut"))) {
        *handled = true;
        Wire idx = convert(l, scalar(RS_TY_USIZE), expression(l, list->items[0])).w;
        Wire args[2] = { field, idx };
        Wire ptr = vec_cfrt_call(l, "cf_vec_get", scalar(RS_TY_PTR), args, 2);
        return value(rt, ptr);
    }
    if (!list->count &&
        (named(name, nl, "first") || named(name, nl, "last") ||
         named(name, nl, "first_mut") || named(name, nl, "last_mut"))) {
        *handled = true;
        Wire len = vec_len_field(l, field);
        bool is_last = named(name, nl, "last") || named(name, nl, "last_mut");
        Wire idx = is_last ? op2(OP_SUB, len, num(1)) : num(0);
        Wire ok = cmp(CC_LO, idx, len);
        Wire args[2] = { field, idx };
        Wire ptr = vec_cfrt_call(l, "cf_vec_get", scalar(RS_TY_PTR), args, 2);
        return vec_option_ptr(l, rt, ok, ptr);
    }
    if (list->count == 1 &&
        (named(name, nl, "split_at") || named(name, nl, "split_at_mut"))) {
        *handled = true;
        Wire at = convert(l, scalar(RS_TY_USIZE), expression(l, list->items[0])).w;
        Wire len = vec_len_field(l, field);
        Wire data = vec_data_field(l, field);
        const RsTupleDef *td = &l->mod->tuples[rt.id];
        Type st0 = tuple_elem_type(td, 0);
        Type st1 = tuple_elem_type(td, 1);
        Wire dest = frame(l, rt);
        Layout rl = layout(l, rt);
        put(l, dest, (int)rl.offsets[0], (Value){st0, data, at});
        put(l, dest, (int)rl.offsets[1],
            (Value){st1, indexed(l, data, et, at), op2(OP_SUB, len, at)});
        return value(rt, dest);
    }
    if (list->count == 1 &&
        (named(name, nl, "remove") || named(name, nl, "swap_remove"))) {
        *handled = true;
        Wire idx = convert(l, scalar(RS_TY_USIZE), expression(l, list->items[0])).w;
        Wire out = frame(l, et);
        Wire args[5] = { field, num(esz), idx, out,
                         num(named(name, nl, "swap_remove") ? 1 : 0) };
        (void)vec_cfrt_call(l, "cf_vec_remove", scalar(RS_TY_I32), args, 5);
        return fetch(l, et, out, 0);
    }
    if (list->count == 2 && named(name, nl, "insert")) {
        *handled = true;
        Wire idx = convert(l, scalar(RS_TY_USIZE), expression(l, list->items[0])).w;
        Value val = typed_expr(l, list->items[1], et);
        Wire tmp = frame(l, et);
        put(l, tmp, 0, val);
        Wire args[4] = { field, num(esz), idx, tmp };
        (void)vec_cfrt_call(l, "cf_vec_insert", scalar(RS_TY_VOID), args, 4);
        return unit();
    }
    if (list->count == 1 && named(name, nl, "truncate")) {
        *handled = true;
        Wire n = convert(l, scalar(RS_TY_USIZE), expression(l, list->items[0])).w;
        Wire args[2] = { field, n };
        (void)vec_cfrt_call(l, "cf_vec_truncate", scalar(RS_TY_VOID), args, 2);
        return unit();
    }
    if (list->count == 2 && named(name, nl, "resize")) {
        *handled = true;
        Wire n = convert(l, scalar(RS_TY_USIZE), expression(l, list->items[0])).w;
        Value val = typed_expr(l, list->items[1], et);
        Wire tmp = frame(l, et);
        put(l, tmp, 0, val);
        Wire args[4] = { field, num(esz), n, tmp };
        (void)vec_cfrt_call(l, "cf_vec_resize", scalar(RS_TY_VOID), args, 4);
        return unit();
    }
    if (list->count == 1 &&
        (named(name, nl, "retain") || named(name, nl, "retain_mut"))) {
        int fid = find_fn_idx(l->mod, list->items[0]);
        if (fid < 0) {
            *handled = true;
            return unit();
        }
        *handled = true;
        const RsFn *cf = &l->mod->fns[fid];
        bool pass_ptr = named(name, nl, "retain_mut");
        if (!pass_ptr && cf->param_count > 0) {
            Type p0 = param_type(&cf->params[0]);
            if (cf->params[0].is_ref || p0.kind == RS_TY_PTR) pass_ptr = true;
        }
        Wire len = vec_len_field(l, field);
        Wire data = vec_data_field(l, field);
        Binding rd = temporary(l, scalar(RS_TY_USIZE));
        Binding wr = temporary(l, scalar(RS_TY_USIZE));
        set(l, rd, value(scalar(RS_TY_USIZE), num(0)));
        set(l, wr, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop = label(), keep = label(), next = label(), done = label();
        mark(loop);
        branch(OP_BRNZ, cmp(CC_GE, get(l, rd).w, len), done);
        Wire addr = indexed(l, data, et, get(l, rd).w);
        Wire argv[MAX_CALL_ARGS];
        unsigned n = 0;
        if (pass_ptr) {
            argv[n++] = addr;
        } else {
            Value iv = fetch(l, et, addr, 0);
            argv[n++] = iv.w;
            if (pair(et)) argv[n++] = iv.hi;
        }
        Wire keepw = call_fn_value(l, fid, scalar(RS_TY_BOOL), argv, n).w;
        branch(OP_BRNZ, keepw, next);
        mark(keep);
        Wire wa = indexed(l, data, et, get(l, wr).w);
        Value mv = fetch(l, et, addr, 0);
        put(l, wa, 0, mv);
        set(l, wr, value(scalar(RS_TY_USIZE),
                          op2(OP_ADD, get(l, wr).w, num(1))));
        mark(next);
        set(l, rd, value(scalar(RS_TY_USIZE),
                          op2(OP_ADD, get(l, rd).w, num(1))));
        jump(loop);
        mark(done);
        Wire targs[2] = { field, get(l, wr).w };
        (void)vec_cfrt_call(l, "cf_vec_truncate", scalar(RS_TY_VOID), targs, 2);
        return unit();
    }
    if (!list->count && named(name, nl, "reverse")) {
        *handled = true;
        Wire args[2] = { field, num(esz) };
        (void)vec_cfrt_call(l, "cf_vec_reverse", scalar(RS_TY_VOID), args, 2);
        return unit();
    }
    if (!list->count &&
        (named(name, nl, "sort") || named(name, nl, "sort_unstable"))) {
        *handled = true;
        slice_sort_range(l, vec_data_field(l, field), et,
                         vec_len_field(l, field));
        return unit();
    }
    if (list->count == 1 &&
        (named(name, nl, "sort_by") || named(name, nl, "sort_unstable_by") ||
         named(name, nl, "sort_by_key") || named(name, nl, "sort_unstable_by_key"))) {
        *handled = true;
        int fid = find_fn_idx(l->mod, list->items[0]);
        bool by_key = named(name, nl, "sort_by_key") ||
                      named(name, nl, "sort_unstable_by_key");
        sort_range_closure(l, vec_data_field(l, field), et,
                           vec_len_field(l, field), fid, by_key);
        return unit();
    }
    if (!list->count &&
        (named(name, nl, "clone") || named(name, nl, "to_vec") ||
         named(name, nl, "to_owned"))) {
        *handled = true;
        Wire dest = frame(l, rt);
        Wire args[3] = { dest, field, num(esz) };
        (void)vec_cfrt_call(l, "cf_vec_clone", scalar(RS_TY_VOID), args, 3);
        return value(rt, dest);
    }
    if (list->count == 1 &&
        (named(name, nl, "extend_from_slice") || named(name, nl, "extend"))) {
        Value src = expression(l, list->items[0]);
        Wire sp = num(0), slen = num(0);
        Type set_t = et;
        bool ok = false;
        if (src.type.kind == RS_TY_STRUCT) {
            Type vet;
            if (lower_vec_info(l, src.type, &vet)) {
                sp = vec_data_field(l, src.w);
                slen = vec_len_field(l, src.w);
                set_t = vet;
                ok = true;
            }
        }
        if (!ok) {
            Type vst, vet;
            Wire vd, vl;
            if (lower_slice_view(l, src, &vst, &vd, &vl, &vet)) {
                sp = vd;
                slen = vl;
                set_t = vet;
                ok = true;
            }
        }
        *handled = true;
        if (!ok) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            return unit();
        }
        (void)set_t;
        Wire args[4] = { field, num(esz), sp, slen };
        (void)vec_cfrt_call(l, "cf_vec_extend_slice", scalar(RS_TY_VOID), args, 4);
        return unit();
    }
    if (list->count == 1 && named(name, nl, "append")) {
        *handled = true;
        Value src = expression(l, list->items[0]);
        Wire src_field = src.w;
        if (src.type.kind != RS_TY_STRUCT && src.type.kind != RS_TY_PTR)
            return unit();
        Wire args[3] = { field, src_field, num(esz) };
        (void)vec_cfrt_call(l, "cf_vec_append", scalar(RS_TY_VOID), args, 3);
        return unit();
    }
    if (list->count == 1 &&
        (named(name, nl, "contains") || named(name, nl, "starts_with") ||
         named(name, nl, "ends_with"))) {
        *handled = true;
        if (named(name, nl, "contains")) {
            Value needle = expression(l, list->items[0]);
            Wire tmp = frame(l, et);
            put(l, tmp, 0, convert(l, et, needle));
            Wire args[3] = { field, num(esz), tmp };
            Wire r = vec_cfrt_call(l, "cf_vec_contains", scalar(RS_TY_I32), args, 3);
            return value(scalar(RS_TY_BOOL), cmp(CC_NE, r, num(0)));
        }
        if (et.kind == RS_TY_U8) {
            Value needle = expression(l, list->items[0]);
            Wire nd, nlen;
            str_pattern_bytes(l, list->items[0], needle, &nd, &nlen);
            int mode = named(name, nl, "starts_with") ? 1 : 2;
            return str_search9(l, vec_data_field(l, field),
                               vec_len_field(l, field), nd, nlen, mode);
        }
        return value(scalar(RS_TY_BOOL), num(0));
    }
    if (!list->count && named(name, nl, "into_boxed_slice")) {
        *handled = true;
        Wire args[1] = { field };
        Wire pair = vec_cfrt_call(l, "cf_vec_into_boxed_slice", scalar(RS_TY_PTR), args, 1);
        Wire dest = frame(l, rt);
        store(scalar(RS_TY_PTR), dest, 0, pair);
        return value(rt, dest);
    }
    return unit();
}

static Value make_dyn_callable(Lower *l, const RsExpr *e, Type t) {
    if (!e) return default_value(l, t);
    if (e->type == RS_TY_DYN) return convert(l, t, expression(l, e));
    const RsExpr *src = e;
    while (src && src->kind == RS_EXPR_BORROW) src = src->u.borrow.expr;
    while (src && src->kind == RS_EXPR_UNARY && src->u.unary.op == RS_UN_DEREF)
        src = src->u.unary.operand;
    int fid = -1;
    if (src && src->kind == RS_EXPR_VAR) {
        int li = find_local_binding(l, src->u.var.name, src->u.var.len);
        if (li >= 0 && l->locals[li].fn_id > 0)
            fid = l->locals[li].fn_id - 1;
        if (fid < 0) fid = find_fn_idx(l->mod, src);
        if (fid < 0 && RS_STR_PREFIX(src->u.var.name, src->u.var.len, "_rs_closure_"))
            fid = find_fn_idx(l->mod, src);
    }
    if (fid < 0 && src && src->kind == RS_EXPR_CALL &&
        RS_STR_PREFIX(src->u.call.name, src->u.call.name_len, "_rs_closure_")) {
        /* Inline closure literal: resolve by the call name. */
        for (size_t k9 = 0; k9 < l->mod->fn_count; k9++)
            if (rs_slice_eq(l->mod->fns[k9].name, l->mod->fns[k9].name_len, src->u.call.name, src->u.call.name_len)) {
                fid = (int)k9;
                break;
            }
    }
    if (fid < 0) return convert(l, t, expression(l, e));
    const RsFn *fn = &l->mod->fns[fid];
    size_t call_arity = (fn->param_count >= fn->closure_cap_count)
                            ? (fn->param_count - fn->closure_cap_count) : 0;
    Wire env = num(0);
    if (fn->closure_cap_count > 0) {
        env = stack_bytes(l, (uint32_t)(fn->closure_cap_count * 16), 8);
        for (size_t ci = 0; ci < fn->closure_cap_count; ci++) {
            const RsParam *p = &fn->params[call_arity + ci];
            int li = find_local_binding(l, p->name, p->name_len);
            if (li < 0) {
                cf_micro_diag_error_at(l->span.line, l->span.col,
                                       "unresolved closure capture '%.*s'",
                                       (int)p->name_len, p->name);
                return default_value(l, t);
            }
            Type ct = param_type(p);
            Value cv = convert(l, ct, get(l, l->locals[li]));
            iter_store_value(l, env, (unsigned)(ci * 16), ct, cv);
        }
    }
    return (Value){t, env, num((uint64_t)fid + 1)};
}
static Value iter_option(Lower *l, int oeid, bool some, Value payload_v) {
    Type ot = type(RS_TY_ENUM, oeid);
    const RsEnumDef *ed = &l->mod->enums[oeid];
    int vid = rs_find_enum_variant(ed, some ? "Some" : "None", 4);
    Wire dest = frame(l, ot);
    tag_store(l, dest, ot, num(vid));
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
    set(l, next_out, get(l, next));
    return get(l, cp);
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
            Type ct = tuple_elem_type(td, i);
            Value cv = fetch(l, ct, item.w, (int)r.offsets[i]);
            Type pt = param_type(&fn->params[pstart + i]);
            cv = convert(l, pt, cv);
            if (fn->params[pstart + i].is_ref && !record(l, pt) &&
                pt.kind != RS_TY_SLICE &&
                !ref_pointee_matches(l, pt, cv.type)) {
                Wire tmp9 = frame(l, pt);

                put(l, tmp9, 0, cv);
                cv.w = tmp9;
                cv.hi = WIRE_NONE;
            }
            if (*n + 1 + pair(pt) > MAX_CALL_ARGS)
                cf_micro_diag_error_at(l->span.line, l->span.col, "too many iterator callback arguments");
            argv[(*n)++] = cv.w;
            if (pair(pt)) argv[(*n)++] = cv.hi;
        }
        return;
    }
    Type pt = param_type(&fn->params[pstart]);
    Value cv = convert(l, pt, item);
    /* A synthetic deref-pattern parameter patched to pointer-to-item
     * type: convert() above already framed the item and returned its
     * address, so spilling again would make the callee load the
     * intermediate pointer instead of the item. */
    bool dp_ptr9 = RS_STR_PREFIX(fn->params[pstart].name, fn->params[pstart].name_len, "_rs_dp_") &&
        pt.kind == RS_TY_PTR && pt.id >= 0 &&
        (size_t)pt.id < l->mod->ptr_count &&
        !l->mod->ptrs[pt.id].is_fn &&
        l->mod->ptrs[pt.id].elem_type == item.type.kind &&
        l->mod->ptrs[pt.id].elem_struct_id == item.type.id &&
        !record(l, item.type);



    if (((fn->params[pstart].is_ref && pt.kind != RS_TY_SLICE) ||
         (RS_STR_PREFIX(fn->params[pstart].name, fn->params[pstart].name_len, "_rs_dp_") &&
          pt.kind == RS_TY_PTR)) &&
        !record(l, pt) && !dp_ptr9) {
        Wire tmp9 = frame(l, pt);

        put(l, tmp9, 0, cv);
        cv.w = tmp9;
        cv.hi = WIRE_NONE;
    }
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
    Wire w = call_resolved(l, fid, hidden ? scalar(RS_TY_VOID) : ret, full, fnargs);
    if (hidden) return fetch(l, ret, dest, 0);
    if (ret.kind == RS_TY_VOID) return unit();
    return value(ret, fp(ret) ? w : narrow(ret, w));
}

static Value iter_next_option(Lower *l, int iter_def_id, Wire iter_base);
static Value iter_next_back_option(Lower *l, int iter_def_id, Wire iter_base);

static Value iter_convert_option(Lower *l, Value src, int dst_eid) {
    if (src.type.id == dst_eid) return src;
    if (src.type.kind != RS_TY_ENUM || src.type.id < 0 ||
        (size_t)src.type.id >= l->mod->enum_count) {
        return default_value(l, type(RS_TY_ENUM, dst_eid));
    }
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
    tag_store(l, dest, dt, num(dnone));
    (void)snone;
    jump(done);
    mark(have);
    tag_store(l, dest, dt, num(dsome));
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
    case RS_ITER_CHARS:
    case RS_ITER_ONCE:
    case RS_ITER_EMPTY:
    case RS_ITER_REPEAT:
    case RS_ITER_RANGE:
    case RS_ITER_ENUMERATE:
    case RS_ITER_SPLIT_WS:
    case RS_ITER_MAP_ENTRIES:
    case RS_ITER_CHUNK:
    case RS_ITER_SPLIT_PAT:
    case RS_ITER_MATCH_INDICES:
    case RS_ITER_UTF8_CHUNKS:
        return true;
    case RS_ITER_STEP:
        return iter_def_is_concrete(mod, d->base1);
    case RS_ITER_MAP:
    case RS_ITER_FLAT_MAP:
    case RS_ITER_FILTER:
    case RS_ITER_TAKE_WHILE:
    case RS_ITER_SKIP_WHILE:
    case RS_ITER_FILTER_MAP:
    case RS_ITER_SCAN:
        return iter_def_is_concrete(mod, d->base1);
    case RS_ITER_CHAIN:
    case RS_ITER_ZIP:
        return iter_def_is_concrete(mod, d->base1) &&
               iter_def_is_concrete(mod, d->base2);
    case RS_ITER_FLATTEN:
        return iter_def_is_concrete(mod, d->base1);
    case RS_ITER_USER:
    case RS_ITER_SUCCESSORS:
    case RS_ITER_FROM_FN:
    case RS_ITER_REPEAT_WITH:
        return true;
    default:
        return false;
    }
}

static bool iter_item_compatible(Lower *l, const RsIterDef *a, const RsIterDef *b) {
    (void)l;
    if (a->item_type != b->item_type) return false;
    if (rs_type_is_unresolved(a->item_type) || rs_type_is_unresolved(b->item_type))
        return false;
    if (a->item_type == RS_TY_ARRAY) {
        if (a->item_sid != b->item_sid) return false;
    } else if (a->item_type >= RS_TY_STRUCT && a->item_type <= RS_TY_DYN) {
        if (a->item_sid != b->item_sid) return false;
    }
    return a->item_sid == b->item_sid || a->item_sid < 0;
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
    return iter_invoke(l, def->fn_idx, fn_ret_type(fn), argv, n);
}

static Value lower_utf8_chunks_from(Lower *l, const RsExpr *e,
                                    Wire ptr, Wire len) {
    Type rt = expr_type(e);
    Wire dest = frame(l, rt);
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
          num((uint64_t)(l->mod->structs[e->struct_id].iter_def)));
    store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, ptr);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, len);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_STATE), 0, num(0));
    return value(rt, dest);
}

static Value iter_next_option(Lower *l, int iter_def_id, Wire iter_base) {
    const RsIterDef *def = &l->mod->iters[iter_def_id];
    Binding result = temporary(l, type(RS_TY_ENUM, def->option_enum));
    unsigned end = label();
#define ITER_SET(v) do { set(l, result, (v)); jump(end); } while (0)
    if (def->kind == RS_ITER_CHARS) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire len = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LEN), 0);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
        Wire isrev = cmp(CC_NE, op2(OP_AND, flags, num(ITER_FLAG_REV)), num(0));
        Binding cpv = temporary(l, scalar(RS_TY_U32));
        set(l, cpv, value(scalar(RS_TY_U32), num(0)));
        unsigned empty = label(), have = label(), fwd_lbl = label(), rev_lbl = label();
        branch(OP_BRNZ, isrev, rev_lbl);
        jump(fwd_lbl);
        mark(rev_lbl);
        {
            unsigned done_scan = label();
            branch(OP_BRZ, cmp(CC_GT, pos, num(0)), done_scan);
            Binding st = temporary(l, scalar(RS_TY_USIZE));
            set(l, st, value(scalar(RS_TY_USIZE), op2(OP_SUB, pos, num(1))));
            unsigned scan = label(), stop = label();
            mark(scan);
            branch(OP_BRZ, cmp(CC_GT, get(l, st).w, num(0)), stop);
            Wire baddr = op2(OP_ADD, ptr, get(l, st).w);
            Wire b = load(scalar(RS_TY_U8), baddr, 0);
            Wire cont = cmp(CC_EQ, op2(OP_AND, b, num(0xC0)), num(0x80));
            branch(OP_BRZ, cont, stop);
            set(l, st, value(scalar(RS_TY_USIZE),
                             op2(OP_SUB, get(l, st).w, num(1))));
            jump(scan);
            mark(stop);
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
                  get(l, st).w);
            Binding next_out = temporary(l, scalar(RS_TY_USIZE));
            Wire cp = iter_utf8_decode(l, ptr, get(l, st).w, next_out, false).w;
            set(l, cpv, value(scalar(RS_TY_U32), cp));
            jump(have);
            mark(done_scan);
            jump(empty);
        }
        mark(fwd_lbl);
        branch(OP_BRNZ, cmp(CC_GE, pos, len), empty);
        {
            Binding next_out = temporary(l, scalar(RS_TY_USIZE));
            Wire cp = iter_utf8_decode(l, ptr, pos, next_out, true).w;
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
                  get(l, next_out).w);
            set(l, cpv, value(scalar(RS_TY_U32), cp));
            jump(have);
        }
        mark(empty);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(have);
        ITER_SET(iter_option(l, def->option_enum, true,
                             convert(l, type(def->item_type, def->item_sid),
                                     value(scalar(RS_TY_U32), get(l, cpv).w))));
    } else if (def->kind == RS_ITER_CHAR_INDICES) {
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
            branch(OP_BRZ, cmp(CC_EQ, get(l, pos).w, num(0)), have);
            store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
                  op2(OP_OR, flags, num(ITER_FLAG_DONE)));
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(have);
            Binding start = temporary(l, scalar(RS_TY_USIZE));
            set(l, start, value(scalar(RS_TY_USIZE), op2(OP_SUB, get(l, pos).w, num(1))));
            mark(scan);
            branch(OP_BRNZ, cmp(CC_LE, get(l, start).w, num(0)), prev_done);
            Wire b = convert(l, scalar(RS_TY_U32), value(scalar(RS_TY_U8),
                load(scalar(RS_TY_U8), op2(OP_ADD, ptr, get(l, start).w), 0))).w;
            Wire cont = cmp(CC_EQ, op2(OP_AND, b, num(0xC0)), num(0x80));
            unsigned not_cont = label();
            branch(OP_BRZ, cont, not_cont);
            set(l, start, value(scalar(RS_TY_USIZE), op2(OP_SUB, get(l, start).w, num(1))));
            jump(scan);
            mark(not_cont);
            mark(prev_done);
            Wire old = get(l, start).w;
            set(l, pos, value(scalar(RS_TY_USIZE), old));
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0, old);
            Binding next_out = temporary(l, scalar(RS_TY_USIZE));
            Wire cp = iter_utf8_decode(l, ptr, old, next_out, false).w;
            Type tt = type(def->item_type, def->item_sid);
            const RsTupleDef *td = &l->mod->tuples[def->item_sid];
            Wire item = frame(l, tt);
            Layout r = layout(l, tt);
            put(l, item, (int)r.offsets[0], value(tuple_elem_type(td, 0), old));
            put(l, item, (int)r.offsets[1], convert(l, tuple_elem_type(td, 1),
                                                      value(scalar(RS_TY_U32), cp)));
            ITER_SET(iter_option(l, def->option_enum, true, value(tt, item)));
        }
        mark(fwd_lbl);
        {
            unsigned have = label();
            branch(OP_BRZ, cmp(CC_GE, get(l, pos).w, len), have);
            store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
                  op2(OP_OR, flags, num(ITER_FLAG_DONE)));
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(have);
            Wire old = get(l, pos).w;
            Binding next_out = temporary(l, scalar(RS_TY_USIZE));
            Wire cp = iter_utf8_decode(l, ptr, old, next_out, true).w;
            Wire next_pos = get(l, next_out).w;
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0, next_pos);
            Type tt = type(def->item_type, def->item_sid);
            const RsTupleDef *td = &l->mod->tuples[def->item_sid];
            Wire item = frame(l, tt);
            Layout r = layout(l, tt);
            put(l, item, (int)r.offsets[0], value(tuple_elem_type(td, 0), old));
            put(l, item, (int)r.offsets[1], convert(l, tuple_elem_type(td, 1),
                                                      value(scalar(RS_TY_U32), cp)));
            ITER_SET(iter_option(l, def->option_enum, true, value(tt, item)));
        }
    } else if (def->kind == RS_ITER_FLATTEN) {
        Wire inner = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        unsigned loop = label(), got = label(), have = label();
        mark(loop);
        Value next = iter_next_option(l, def->base1, inner);
        const RsEnumDef *bed = &l->mod->enums[next.type.id];
        int bsome = rs_find_enum_variant(bed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(bsome)), got);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(got);
        Value item = payload(l, next, bsome);
        if (item.type.kind == RS_TY_ENUM && item.type.id >= 0 &&
            (size_t)item.type.id < l->mod->enum_count) {
            const RsEnumDef *ied = &l->mod->enums[item.type.id];
            int isome = rs_find_enum_variant(ied, "Some", 4);
            if (isome < 0) isome = rs_find_enum_variant(ied, "Ok", 2);
            if (isome >= 0 && ied->variants[isome].has_payload) {
                branch(OP_BRNZ, cmp(CC_EQ, tag(l, item), num(isome)), have);
                jump(loop);
                mark(have);
                Value pv = payload(l, item, isome);
                Type ot = type(def->item_type, def->item_sid);
                ITER_SET(iter_option(l, def->option_enum, true,
                                     convert(l, ot, pv)));
            } else {
                Type ot = type(def->item_type, def->item_sid);
                ITER_SET(iter_option(l, def->option_enum, true,
                                     convert(l, ot, item)));
            }
        } else {
            Type ot = type(def->item_type, def->item_sid);
            ITER_SET(iter_option(l, def->option_enum, true,
                                 convert(l, ot, item)));
        }
    } else if (def->kind == RS_ITER_ENUMERATE) {
        if (def->base1 >= 0) {
            Wire inner = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
            Value next = iter_next_option(l, def->base1, inner);
            const RsEnumDef *bed = &l->mod->enums[next.type.id];
            int bsome = rs_find_enum_variant(bed, "Some", 4);
            unsigned got = label();
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(bsome)), got);
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(got);
            Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
                  op2(OP_ADD, pos, num(1)));
            Value item = payload(l, next, bsome);
            Type tt = type(def->item_type, def->item_sid);
            const RsTupleDef *td = &l->mod->tuples[def->item_sid];
            Layout tl = layout(l, tt);
            Wire dest = frame(l, tt);
            put(l, dest, (int)tl.offsets[0], value(scalar(RS_TY_USIZE), pos));
            put(l, dest, (int)tl.offsets[1], convert(l, tuple_elem_type(td, 1), item));
            ITER_SET(iter_option(l, def->option_enum, true, value(tt, dest)));
        } else {
            Wire len = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LEN), 0);
            Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
            unsigned empty = label(), have = label();
            branch(OP_BRNZ, cmp(CC_GE, pos, len), empty);
            {
                Value item = iter_index_item(l, iter_def_id, iter_base, pos);
                store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
                      op2(OP_ADD, pos, num(1)));
                ITER_SET(iter_option(l, def->option_enum, true, item));
            }
            mark(empty);
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
        }
    } else if (def->kind == RS_ITER_MAP_ENTRIES) {
        Wire handle = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
        Wire lenw = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LEN), 0);
        Wire base = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_MBASE), 0);
        Wire mend = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_MEND), 0);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        unsigned empty = label();
        branch(OP_BRNZ, cmp(CC_GE, pos, lenw), empty);
        {
            Wire fwd = op2(OP_ADD, base, pos);
            Wire rev = op2(OP_ADD, base, op2(OP_SUB, op2(OP_SUB, mend, num(1)), pos));
            Wire actual = mux(cmp(CC_NE, op2(OP_AND, flags, num(ITER_FLAG_REV)), num(0)),
                              rev, fwd);
            Value item = iter_map_entry_value(l, def, handle, actual);
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
                  op2(OP_ADD, pos, num(1)));
            ITER_SET(iter_option(l, def->option_enum, true, item));
        }
        mark(empty);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
    } else if (def->kind == RS_ITER_SPLIT_WS) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire lenw = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LEN), 0);
        Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
        Wire wstart = WIRE_NONE, wend = WIRE_NONE;
        Wire ok = iter_splitws_bounds(l, ptr, lenw, pos, &wstart, &wend);
        unsigned none = label();
        branch(OP_BRZ, ok, none);
        store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0, wend);
        Type slit = type(def->item_type, def->item_sid);
        Value slicev = (Value){slit, op2(OP_ADD, ptr, wstart),
                               op2(OP_SUB, wend, wstart)};
        ITER_SET(iter_option(l, def->option_enum, true, slicev));
        mark(none);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
    } else if (def->kind == RS_ITER_SLICE) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire len = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LEN), 0);
        Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        Binding bp = temporary(l, scalar(RS_TY_USIZE));
        unsigned empty = label(), rev_lbl = label(), fwd_lbl = label(), have = label();
        {
            Wire backc2 = mux(cmp(CC_NE, op2(OP_AND, flags, num(ITER_FLAG_BACKINIT)), num(0)),
                              load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_SECOND), 0),
                              num(0));
            branch(OP_BRNZ, cmp(CC_GE, op2(OP_ADD, pos, backc2), len), empty);
        }
        branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_REV)), rev_lbl);
        jump(fwd_lbl);
        mark(rev_lbl);
        set(l, bp, value(scalar(RS_TY_USIZE), op2(OP_SUB, op2(OP_SUB, len, num(1)), pos)));
        jump(have);
        mark(fwd_lbl);
        set(l, bp, value(scalar(RS_TY_USIZE), pos));
        mark(have);
        {
            Wire next_pos = op2(OP_ADD, pos, num(1));
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0, next_pos);
            Type elem = type(def->base_elem_type, def->base_elem_sid);
            /* The def may carry the template element id (layout with
             * unresolved payloads); the item pointer def, when present,
             * names the concrete instance used for the stride. */
            if (def->item_type == RS_TY_PTR && def->item_sid >= 0 &&
                (size_t)def->item_sid < l->mod->ptr_count) {
                const RsPtrDef *ip9 = &l->mod->ptrs[def->item_sid];
                if (rs_type_is_unresolved(elem.kind) ||
                    ip9->elem_type == elem.kind) {
                    Type ie9 = type(ip9->elem_type, ip9->elem_struct_id);
                    if (ip9->elem_type == RS_TY_ARRAY) {
                        ie9.len = ip9->arr_len;
                        ie9.elem = ip9->arr_elem_type;
                        ie9.elem_id = ip9->arr_elem_sid;
                    }
                    elem = ie9;
                }
            }
            Value item;
            if (def->item_type == RS_TY_PTR && def->item_sid >= 0 &&
                (size_t)def->item_sid < l->mod->ptr_count &&
                l->mod->ptrs[def->item_sid].elem_type == elem.kind &&
                l->mod->ptrs[def->item_sid].elem_struct_id == elem.id)
                item = value(type(def->item_type, def->item_sid),
                             indexed(l, ptr, elem, get(l, bp).w));
            else
                item = fetch(l, elem, indexed(l, ptr, elem, get(l, bp).w), 0);
            ITER_SET(iter_option(l, def->option_enum, true, item));
        }
        mark(empty);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
    } else if (def->kind == RS_ITER_STEP) {
        Wire inner = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire stepw = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_STATE), 0);
        Wire stepv = mux(cmp(CC_NE, stepw, num(0)), stepw, num(1));
        Binding stepb = temporary(l, scalar(RS_TY_USIZE));
        set(l, stepb, value(scalar(RS_TY_USIZE), stepv));
        Binding skip = temporary(l, scalar(RS_TY_USIZE));
        set(l, skip, value(scalar(RS_TY_USIZE),
                           load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0)));
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        if (def->base1 >= 0 && (size_t)def->base1 < l->mod->iter_count &&
            l->mod->iters[def->base1].kind == RS_ITER_SLICE) {
            unsigned notrev = label();
            Wire isrev0 = cmp(CC_NE, op2(OP_AND, flags, num(ITER_FLAG_REV)), num(0));
            branch(OP_BRZ, isrev0, notrev);
            {
                const RsIterDef *bd = &l->mod->iters[def->base1];
                Wire bptr = load(scalar(RS_TY_PTR), offset(inner, ITER_OFF_PTR), 0);
                Wire blen = load(scalar(RS_TY_USIZE), offset(inner, ITER_OFF_LEN), 0);
                Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
                Wire cnt = op2(OP_UDIV,
                               op2(OP_ADD, blen, op2(OP_SUB, stepv, num(1))),
                               stepv);
                unsigned none = label();
                branch(OP_BRNZ, cmp(CC_GE, pos, cnt), none);
                Wire idx = op2(OP_MUL,
                               op2(OP_SUB, op2(OP_SUB, cnt, num(1)), pos),
                               stepv);
                store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
                      op2(OP_ADD, pos, num(1)));
                Type elem = type(bd->base_elem_type, bd->base_elem_sid);
                Value item;
                if (def->item_type == RS_TY_PTR && def->item_sid >= 0 &&
                    (size_t)def->item_sid < l->mod->ptr_count &&
                    l->mod->ptrs[def->item_sid].elem_type == elem.kind &&
                    l->mod->ptrs[def->item_sid].elem_struct_id == elem.id)
                    item = value(type(def->item_type, def->item_sid),
                                 indexed(l, bptr, elem, idx));
                else
                    item = fetch(l, elem, indexed(l, bptr, elem, idx), 0);
                item = convert(l, type(def->item_type, def->item_sid), item);
                ITER_SET(iter_option(l, def->option_enum, true, item));
                mark(none);
                ITER_SET(iter_option(l, def->option_enum, false, unit()));
            }
            mark(notrev);
        }
        Binding opt = temporary(l, type(RS_TY_ENUM, def->option_enum));
        unsigned loop = label(), crev = label(), cfwd = label(), consumed = label();
        unsigned got = label(), yield_lbl = label();
        mark(loop);
        branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_REV)), crev);
        jump(cfwd);
        mark(crev);
        set(l, opt, iter_next_back_option(l, def->base1, inner));
        jump(consumed);
        mark(cfwd);
        set(l, opt, iter_next_option(l, def->base1, inner));
        mark(consumed);
        {
            const RsEnumDef *ed = &l->mod->enums[def->option_enum];
            int some_v = rs_find_enum_variant(ed, "Some", 4);
            Value cv = get(l, opt);
            unsigned have = label();
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, cv), num(some_v)), have);
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(have);
        }
        branch(OP_BRZ, cmp(CC_GT, get(l, skip).w, num(0)), yield_lbl);
        set(l, skip, value(scalar(RS_TY_USIZE),
                           op2(OP_SUB, get(l, skip).w, num(1))));
        store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
              get(l, skip).w);
        jump(loop);
        mark(yield_lbl);
        store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
              op2(OP_SUB, get(l, stepb).w, num(1)));
        {
            Value ov = get(l, opt);
            if (ov.type.kind == RS_TY_ENUM && ov.type.id != def->option_enum)
                ov = iter_convert_option(l, ov, def->option_enum);
            ITER_SET(ov);
        }
    } else if (def->kind == RS_ITER_UTF8_CHUNKS) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire len = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LEN), 0);
        Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
        unsigned none = label();
        branch(OP_BRNZ, cmp(CC_GE, pos, len), none);
        Binding cur = temporary(l, scalar(RS_TY_USIZE));
        set(l, cur, value(scalar(RS_TY_USIZE), pos));
        unsigned vloop = label(), vdone = label();
        mark(vloop);
        branch(OP_BRNZ, cmp(CC_GE, get(l, cur).w, len), vdone);
        Wire c = get(l, cur).w;
        Wire b0 = load(scalar(RS_TY_U8), op2(OP_ADD, ptr, c), 0);
        Wire lenm1 = op2(OP_SUB, len, num(1));
        Wire i1 = op2(OP_ADD, c, num(1));
        Wire i2 = op2(OP_ADD, c, num(2));
        Wire i3 = op2(OP_ADD, c, num(3));
        Wire cl1 = mux(cmp(CC_LT, i1, len), i1, lenm1);
        Wire cl2 = mux(cmp(CC_LT, i2, len), i2, lenm1);
        Wire cl3 = mux(cmp(CC_LT, i3, len), i3, lenm1);
        Wire b1 = load(scalar(RS_TY_U8), op2(OP_ADD, ptr, cl1), 0);
        Wire b2 = load(scalar(RS_TY_U8), op2(OP_ADD, ptr, cl2), 0);
        Wire b3 = load(scalar(RS_TY_U8), op2(OP_ADD, ptr, cl3), 0);
        Wire has1 = cmp(CC_LT, i1, len);
        Wire has2 = cmp(CC_LT, i2, len);
        Wire has3 = cmp(CC_LT, i3, len);
        Wire cont1 = op2(OP_AND, has1,
                         cmp(CC_EQ, op2(OP_AND, b1, num(0xC0)), num(0x80)));
        Wire cont2 = op2(OP_AND, has2,
                         cmp(CC_EQ, op2(OP_AND, b2, num(0xC0)), num(0x80)));
        Wire cont3 = op2(OP_AND, has3,
                         cmp(CC_EQ, op2(OP_AND, b3, num(0xC0)), num(0x80)));
        Wire s_ascii = cmp(CC_LT, b0, num(0x80));
        Wire s_2 = op2(OP_AND,
                       op2(OP_AND, cmp(CC_GE, b0, num(0xC2)),
                           cmp(CC_LE, b0, num(0xDF))), cont1);
        Wire b1cont = op2(OP_AND, cmp(CC_GE, b1, num(0x80)),
                          cmp(CC_LE, b1, num(0xBF)));
        Wire s_e0 = op2(OP_AND,
                        op2(OP_AND, cmp(CC_EQ, b0, num(0xE0)), has1),
                        op2(OP_AND, op2(OP_AND, cmp(CC_GE, b1, num(0xA0)),
                                        cmp(CC_LE, b1, num(0xBF))), cont2));
        Wire s_ed = op2(OP_AND,
                        op2(OP_AND, cmp(CC_EQ, b0, num(0xED)), has1),
                        op2(OP_AND, op2(OP_AND, cmp(CC_GE, b1, num(0x80)),
                                        cmp(CC_LE, b1, num(0x9F))), cont2));
        Wire s_3g = op2(OP_AND,
                        op2(OP_AND,
                            op2(OP_AND, cmp(CC_GE, b0, num(0xE1)),
                                cmp(CC_LE, b0, num(0xEF))),
                            op2(OP_AND, cmp(CC_NE, b0, num(0xE0)),
                                cmp(CC_NE, b0, num(0xED)))),
                        op2(OP_AND, cont1, cont2));
        Wire s_3 = op2(OP_OR, op2(OP_OR, s_e0, s_ed), s_3g);
        Wire s_f0 = op2(OP_AND,
                        op2(OP_AND, cmp(CC_EQ, b0, num(0xF0)), has1),
                        op2(OP_AND, op2(OP_AND, cmp(CC_GE, b1, num(0x90)),
                                        cmp(CC_LE, b1, num(0xBF))),
                            op2(OP_AND, cont2, cont3)));
        Wire s_f4 = op2(OP_AND,
                        op2(OP_AND, cmp(CC_EQ, b0, num(0xF4)), has1),
                        op2(OP_AND, b1cont, op2(OP_AND, cont2, cont3)));
        Wire s_4g = op2(OP_AND,
                        op2(OP_AND, cmp(CC_GE, b0, num(0xF1)),
                            cmp(CC_LE, b0, num(0xF3))),
                        op2(OP_AND, cont1, op2(OP_AND, cont2, cont3)));
        Wire s_4 = op2(OP_OR, op2(OP_OR, s_f0, s_f4), s_4g);
        Wire step = mux(s_ascii, num(1),
                        mux(s_2, num(2),
                            mux(s_3, num(3), mux(s_4, num(4), num(0)))));
        branch(OP_BRZ, step, vdone);
        set(l, cur, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, cur).w, step)));
        jump(vloop);
        mark(vdone);
        Wire vend = get(l, cur).w;
        Wire vlen = op2(OP_SUB, vend, pos);
        Wire hasv = cmp(CC_NE, vlen, num(0));
        Wire nextpos = mux(hasv, vend, op2(OP_ADD, pos, num(1)));
        store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0, nextpos);
        Wire invlen = mux(hasv, num(0), num(1));
        Wire vptr = op2(OP_ADD, ptr, pos);
        Wire iptr = op2(OP_ADD, ptr, pos);
        Type it = type(def->item_type, def->item_sid);
        Wire chunk = frame(l, it);
        const RsStructDef *csd = &l->mod->structs[def->item_sid];
        Layout cl = layout(l, it);
        Type ft0 = field_type(&csd->fields[0]);
        Type ft1 = field_type(&csd->fields[1]);
        put(l, chunk, (int)cl.offsets[0], (Value){ft0, vptr, vlen});
        put(l, chunk, (int)cl.offsets[1], (Value){ft1, iptr, invlen});
        ITER_SET(iter_option(l, def->option_enum, true, value(it, chunk)));
        mark(none);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
    } else if (def->kind == RS_ITER_CHUNK) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire len = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LEN), 0);
        Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
        Wire k = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_STATE), 0);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        Wire isrev = cmp(CC_NE, op2(OP_AND, flags, num(ITER_FLAG_REV)), num(0));
        Wire ksafe = mux(cmp(CC_NE, k, num(0)), k, num(1));
        Binding startb = temporary(l, scalar(RS_TY_USIZE));
        Binding takeb = temporary(l, scalar(RS_TY_USIZE));
        Binding nextposb = temporary(l, scalar(RS_TY_USIZE));
        Binding validb = temporary(l, scalar(RS_TY_BOOL));
        int mode = def->map_mode;
        if (mode == 0) {
            Wire valid = op2(OP_AND, cmp(CC_NE, k, num(0)),
                             cmp(CC_LE, op2(OP_ADD, pos, k), len));
            Wire start_f = pos;
            Wire start_r = op2(OP_SUB, op2(OP_SUB, len, k), pos);
            set(l, startb, value(scalar(RS_TY_USIZE),
                                 mux(isrev, start_r, start_f)));
            set(l, takeb, value(scalar(RS_TY_USIZE), k));
            set(l, nextposb, value(scalar(RS_TY_USIZE), op2(OP_ADD, pos, num(1))));
            set(l, validb, value(scalar(RS_TY_BOOL), valid));
        } else if (mode == 1 || mode == 4) {
            Wire rem = op2(OP_SUB, len, pos);
            Wire take_f = mux(cmp(CC_LT, k, rem), k, rem);
            Wire valid_f = op2(OP_AND, cmp(CC_NE, k, num(0)),
                               cmp(CC_LT, pos, len));
            Wire next_f = op2(OP_ADD, pos, take_f);
            Wire cnt = op2(OP_UDIV,
                           op2(OP_ADD, len, op2(OP_SUB, ksafe, num(1))),
                           ksafe);
            Wire valid_r = op2(OP_AND, cmp(CC_NE, k, num(0)),
                               cmp(CC_LT, pos, cnt));
            Wire idx = op2(OP_SUB, op2(OP_SUB, cnt, num(1)), pos);
            Wire start_r = op2(OP_MUL, idx, k);
            Wire rem_r = op2(OP_SUB, len, start_r);
            Wire take_r = mux(cmp(CC_LT, ksafe, rem_r), ksafe, rem_r);
            Wire next_r = op2(OP_ADD, pos, num(1));
            set(l, startb, value(scalar(RS_TY_USIZE), mux(isrev, start_r, pos)));
            set(l, takeb, value(scalar(RS_TY_USIZE), mux(isrev, take_r, take_f)));
            set(l, nextposb, value(scalar(RS_TY_USIZE), mux(isrev, next_r, next_f)));
            set(l, validb, value(scalar(RS_TY_BOOL), mux(isrev, valid_r, valid_f)));
        } else if (mode == 2 || mode == 6) {
            Wire valid_f = op2(OP_AND, cmp(CC_NE, k, num(0)),
                               cmp(CC_LE, op2(OP_ADD, pos, k), len));
            Wire next_f = op2(OP_ADD, pos, k);
            Wire cnt = op2(OP_UDIV, len, ksafe);
            Wire valid_r = op2(OP_AND, cmp(CC_NE, k, num(0)),
                               cmp(CC_LT, pos, cnt));
            Wire idx = op2(OP_SUB, op2(OP_SUB, cnt, num(1)), pos);
            Wire start_r = op2(OP_MUL, idx, ksafe);
            Wire next_r = op2(OP_ADD, pos, num(1));
            set(l, startb, value(scalar(RS_TY_USIZE), mux(isrev, start_r, pos)));
            set(l, takeb, value(scalar(RS_TY_USIZE), k));
            set(l, nextposb, value(scalar(RS_TY_USIZE), mux(isrev, next_r, next_f)));
            set(l, validb, value(scalar(RS_TY_BOOL), mux(isrev, valid_r, valid_f)));
        } else if (mode == 3) {
            Wire rem = op2(OP_SUB, len, pos);
            Wire take_f = mux(cmp(CC_LT, k, rem), k, rem);
            Wire start_f = op2(OP_SUB, rem, take_f);
            Wire valid_f = op2(OP_AND, cmp(CC_NE, k, num(0)),
                               cmp(CC_LT, pos, len));
            Wire next_f = op2(OP_ADD, pos, take_f);
            Wire cnt = op2(OP_UDIV,
                           op2(OP_ADD, len, op2(OP_SUB, ksafe, num(1))),
                           ksafe);
            Wire valid_r = op2(OP_AND, cmp(CC_NE, k, num(0)),
                               cmp(CC_LT, pos, cnt));
            Wire leftover = op2(OP_UMOD, len, ksafe);
            Wire haslo = cmp(CC_NE, leftover, num(0));
            Wire pos0 = cmp(CC_EQ, pos, num(0));
            Wire prev = op2(OP_SUB, pos, num(1));
            Wire start_lo = mux(pos0, num(0),
                                op2(OP_ADD, leftover,
                                    op2(OP_MUL, prev, ksafe)));
            Wire take_lo = mux(pos0, leftover, ksafe);
            Wire start_r = mux(haslo, start_lo, op2(OP_MUL, pos, ksafe));
            Wire take_r = mux(haslo, take_lo, ksafe);
            Wire next_r = op2(OP_ADD, pos, num(1));
            set(l, startb, value(scalar(RS_TY_USIZE), mux(isrev, start_r, start_f)));
            set(l, takeb, value(scalar(RS_TY_USIZE), mux(isrev, take_r, take_f)));
            set(l, nextposb, value(scalar(RS_TY_USIZE), mux(isrev, next_r, next_f)));
            set(l, validb, value(scalar(RS_TY_BOOL), mux(isrev, valid_r, valid_f)));
        } else {
            Wire cnt = op2(OP_UDIV, len, ksafe);
            Wire valid_f = op2(OP_AND, cmp(CC_NE, k, num(0)),
                               cmp(CC_LT, pos, cnt));
            Wire start_f = op2(OP_SUB, len,
                               op2(OP_MUL, op2(OP_ADD, pos, num(1)), ksafe));
            Wire valid_r = op2(OP_AND, cmp(CC_NE, k, num(0)),
                               cmp(CC_LT, pos, cnt));
            Wire idx = op2(OP_SUB, op2(OP_SUB, cnt, num(1)), pos);
            Wire start_r = op2(OP_SUB, len,
                               op2(OP_MUL, op2(OP_ADD, idx, num(1)), ksafe));
            Wire nextp = op2(OP_ADD, pos, num(1));
            set(l, startb, value(scalar(RS_TY_USIZE), mux(isrev, start_r, start_f)));
            set(l, takeb, value(scalar(RS_TY_USIZE), ksafe));
            set(l, nextposb, value(scalar(RS_TY_USIZE), nextp));
            set(l, validb, value(scalar(RS_TY_BOOL), mux(isrev, valid_r, valid_f)));
        }
        unsigned none = label();
        branch(OP_BRZ, get(l, validb).w, none);
        store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
              get(l, nextposb).w);
        {
            Type et = type(def->base_elem_type, def->base_elem_sid);
            Type st = type(def->item_type, def->item_sid);
            Wire sp = indexed(l, ptr, et, get(l, startb).w);
            Value sv = {st, sp, get(l, takeb).w};
            ITER_SET(iter_option(l, def->option_enum, true, sv));
        }
        mark(none);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
    } else if (def->kind == RS_ITER_MATCH_INDICES) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire len = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LEN), 0);
        Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
        Wire sep = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_SECOND), 0);
        Wire seplen = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_MBASE), 0);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        unsigned none = label();
        branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_DONE)), none);
        Wire isrevw = op2(OP_AND, flags, num(ITER_FLAG_REV));
        Wire isrev = cmp(CC_NE, isrevw, num(0));
        Wire slen = mux(isrev, pos, op2(OP_SUB, len, pos));
        Wire sptr = mux(isrev, ptr, op2(OP_ADD, ptr, pos));
        Type fp[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                       scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                       scalar(RS_TY_I32) };
        Wire fa[5] = { sptr, slen, sep, seplen,
                       convert(l, scalar(RS_TY_I32),
                               value(scalar(RS_TY_U32), isrevw)).w };
        Wire rel = call(l, true,
                        runtime_cfrt_fn(l, "cf_rust_str_find",
                                        scalar(RS_TY_I64), fp, 5),
                        scalar(RS_TY_I64), fa, 5);
        branch(OP_BRZ, cmp(CC_GE, rel, num(0)), none);
        Wire relw = convert(l, scalar(RS_TY_USIZE),
                            value(scalar(RS_TY_I64), rel)).w;
        Wire mpos = mux(isrev, relw, op2(OP_ADD, pos, relw));
        Wire steplen = mux(cmp(CC_GT, seplen, num(0)), seplen, num(1));
        Wire newpos = op2(OP_ADD, mpos, steplen);
        Wire fwd_done = cmp(CC_GE, newpos, len);
        Wire rev_done = op2(OP_AND, isrev, cmp(CC_EQ, mpos, num(0)));
        Wire done_now = op2(OP_OR, rev_done,
                            op2(OP_AND, cmp(CC_EQ, isrevw, num(0)), fwd_done));
        store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
              mux(isrev, mpos, newpos));
        store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags,
                  mux(done_now, num(ITER_FLAG_DONE), num(0))));
        Type it = type(def->item_type, def->item_sid);
        Wire tf = frame(l, it);
        if (it.kind == RS_TY_TUPLE && it.id >= 0 &&
            (size_t)it.id < l->mod->tuple_count &&
            l->mod->tuples[it.id].count >= 2) {
            Layout tl = layout(l, it);
            Type st1 = tuple_elem_type(&l->mod->tuples[it.id], 1);
            put(l, tf, (int)tl.offsets[0], value(scalar(RS_TY_USIZE), mpos));
            put(l, tf, (int)tl.offsets[1],
                (Value){st1, op2(OP_ADD, ptr, mpos), seplen});
        }
        ITER_SET(iter_option(l, def->option_enum, true, value(it, tf)));
        mark(none);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
    } else if (def->kind == RS_ITER_SPLIT_PAT) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire len = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LEN), 0);
        Wire sep = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_SECOND), 0);
        Wire seplen = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_MBASE), 0);
        unsigned none = label(), final_lbl = label(), helper_lbl = label(), got = label();
        unsigned loop_lbl = label();
        Binding startb = temporary(l, scalar(RS_TY_USIZE));
        Binding endb = temporary(l, scalar(RS_TY_USIZE));
        mark(loop_lbl);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
        Wire lim = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LIMIT), 0);
        branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_DONE)), none);
        branch(OP_BRNZ, cmp(CC_EQ, lim, num(1)), final_lbl);
        jump(helper_lbl);
        mark(helper_lbl);
        {
            Wire out_start = stack_bytes(l, 8, 8);
            Wire out_end = stack_bytes(l, 8, 8);
            Wire isrev = convert(l, scalar(RS_TY_I32),
                                 value(scalar(RS_TY_U32),
                                       op2(OP_AND, flags, num(ITER_FLAG_REV)))).w;
            Type p[10] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                           scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                           scalar(RS_TY_I32), scalar(RS_TY_PTR),
                           scalar(RS_TY_PTR), scalar(RS_TY_PTR),
                           scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
            Wire a[10] = { ptr, len, sep, seplen, isrev,
                           offset(iter_base, ITER_OFF_POS),
                           offset(iter_base, ITER_OFF_MEND),
                           offset(iter_base, ITER_OFF_FLAGS),
                           out_start, out_end };
            Wire ok = call(l, true,
                           runtime_cfrt_fn(l, "cf_rust_str_split_next",
                                           scalar(RS_TY_I32), p, 10),
                           scalar(RS_TY_I32), a, 10);
            branch(OP_BRZ, ok, none);
            set(l, startb, value(scalar(RS_TY_USIZE),
                                 load(scalar(RS_TY_USIZE), out_start, 0)));
            set(l, endb, value(scalar(RS_TY_USIZE),
                               load(scalar(RS_TY_USIZE), out_end, 0)));
            Wire nlim = mux(cmp(CC_NE, lim, num(0)),
                            op2(OP_SUB, lim, num(1)), num(0));
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LIMIT), 0, nlim);
            jump(got);
        }
        mark(final_lbl);
        {
            Wire isrev = cmp(CC_NE, op2(OP_AND, flags, num(ITER_FLAG_REV)), num(0));
            set(l, startb, value(scalar(RS_TY_USIZE),
                                 mux(isrev, num(0), pos)));
            set(l, endb, value(scalar(RS_TY_USIZE),
                               mux(isrev, pos, len)));
            store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
                  op2(OP_OR, flags, num(ITER_FLAG_DONE)));
            jump(got);
        }
        mark(none);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(got);
        {
            Wire fnow = load(scalar(RS_TY_U32),
                             offset(iter_base, ITER_OFF_FLAGS), 0);
            Wire isrev = cmp(CC_NE, op2(OP_AND, fnow, num(ITER_FLAG_REV)), num(0));
            Wire isdone = op2(OP_AND, fnow, num(ITER_FLAG_DONE));
            Wire isterm = cmp(CC_NE,
                              op2(OP_AND, fnow,
                                  num(ITER_FLAG_TERMINATOR | ITER_FLAG_LINES)),
                              num(0));
            Wire emptyseg = cmp(CC_EQ, get(l, startb).w, get(l, endb).w);
            Wire endatlen = cmp(CC_EQ, get(l, endb).w, len);
            /* Reverse lines/terminator: drop the initial empty segment
             * caused by a trailing separator, then continue to the next. */
            unsigned not_revskip = label();
            branch(OP_BRZ, op2(OP_AND,
                               op2(OP_AND, isrev, isterm),
                               op2(OP_AND,
                                    op2(OP_AND, emptyseg, endatlen),
                                    cmp(CC_EQ, isdone, num(0)))),
                   not_revskip);
            jump(loop_lbl);
            mark(not_revskip);
            Wire modebits = op2(OP_AND, fnow,
                                num(ITER_FLAG_TERMINATOR |
                                    ITER_FLAG_INCLUSIVE |
                                    ITER_FLAG_LINES));
            Wire allow_empty =
                op2(OP_AND, op2(OP_AND, isrev, isterm),
                    cmp(CC_GT, len, num(0)));
            unsigned notsup = label();
            branch(OP_BRZ, op2(OP_AND,
                               cmp(CC_NE, modebits, num(0)),
                               op2(OP_AND,
                                    cmp(CC_NE, isdone, num(0)),
                                    op2(OP_AND, emptyseg,
                                         cmp(CC_EQ, allow_empty, num(0))))),
                   notsup);
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(notsup);
            unsigned notcr = label();
            branch(OP_BRZ, op2(OP_AND,
                               op2(OP_AND, cmp(CC_NE, fnow, num(0)),
                                    cmp(CC_NE, op2(OP_AND, fnow,
                                                   num(ITER_FLAG_LINES)),
                                        num(0))),
                               op2(OP_AND,
                                    cmp(CC_GT, get(l, endb).w, get(l, startb).w),
                                    op2(OP_AND,
                                         cmp(CC_LT, get(l, endb).w, len),
                                         cmp(CC_GT, op2(OP_AND, fnow,
                                                        num(ITER_FLAG_LINES)),
                                             num(0))))),
                   notcr);
            {
                /* Strip CR only when the line ends at a newline. */
                Wire chpos = op2(OP_ADD, ptr, get(l, endb).w);
                Wire ch = load(scalar(RS_TY_U8), chpos, 0);
                unsigned skipcr = label();
                branch(OP_BRZ, cmp(CC_EQ, ch, num('\n')), skipcr);
                Wire crpos = op2(OP_ADD, ptr,
                                 op2(OP_SUB, get(l, endb).w, num(1)));
                Wire cr = load(scalar(RS_TY_U8), crpos, 0);
                branch(OP_BRZ, cmp(CC_EQ, cr, num('\r')), skipcr);
                set(l, endb, value(scalar(RS_TY_USIZE),
                                   op2(OP_SUB, get(l, endb).w, num(1))));
                mark(skipcr);
            }
            mark(notcr);
            unsigned notincl = label();
            branch(OP_BRZ, op2(OP_AND,
                               cmp(CC_NE, op2(OP_AND, fnow,
                                              num(ITER_FLAG_INCLUSIVE)),
                                   num(0)),
                               op2(OP_AND, cmp(CC_EQ, isdone, num(0)),
                                    cmp(CC_EQ, isrev, num(0)))),
                   notincl);
            set(l, endb, value(scalar(RS_TY_USIZE),
                               op2(OP_ADD, get(l, endb).w, seplen)));
            mark(notincl);
        }
        {
            Type slit = type(def->item_type, def->item_sid);
            Wire sp = op2(OP_ADD, ptr, get(l, startb).w);
            Wire sl = op2(OP_SUB, get(l, endb).w, get(l, startb).w);
            ITER_SET(iter_option(l, def->option_enum, true,
                                 (Value){slit, sp, sl}));
        }
    } else if (def->kind == RS_ITER_TAKE) {
        Wire inner = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
        Wire limit = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_STATE), 0);
        unsigned done_lbl = label();
        branch(OP_BRNZ, cmp(CC_GE, pos, limit), done_lbl);
        {
            Value n = iter_next_option(l, def->base1, inner);
            const RsEnumDef *bed = &l->mod->enums[n.type.id];
            int some_v = rs_find_enum_variant(bed, "Some", 4);
            unsigned got = label();
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, n), num(some_v)), got);
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0, limit);
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(got);
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
                  op2(OP_ADD, pos, num(1)));
            Value item = payload(l, n, some_v);
            ITER_SET(iter_option(l, def->option_enum, true, item));
        }
        mark(done_lbl);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
    } else if (def->kind == RS_ITER_SKIP) {
        Wire inner = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Binding sk = temporary(l, scalar(RS_TY_USIZE));
        set(l, sk, value(scalar(RS_TY_USIZE),
                         load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0)));
        Wire want = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_STATE), 0);
        unsigned loop = label(), loop_done = label(), empty = label();
        mark(loop);
        branch(OP_BRNZ, cmp(CC_GE, get(l, sk).w, want), loop_done);
        {
            Value n = iter_next_option(l, def->base1, inner);
            const RsEnumDef *bed = &l->mod->enums[n.type.id];
            int some_v = rs_find_enum_variant(bed, "Some", 4);
            branch(OP_BRZ, cmp(CC_EQ, tag(l, n), num(some_v)), empty);
            set(l, sk, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, sk).w, num(1))));
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0, get(l, sk).w);
            jump(loop);
        }
        mark(empty);
        store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0, want);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(loop_done);
        {
            Value n = iter_next_option(l, def->base1, inner);
            ITER_SET(n);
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
    } else if (def->kind == RS_ITER_FLAT_MAP) {
        Wire base = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire cell = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_SECOND), 0);
        Type inner_t = type(def->state_type, def->state_sid);
        int inner_def = (inner_t.kind == RS_TY_STRUCT && inner_t.id >= 0 &&
                         (size_t)inner_t.id < l->mod->struct_count &&
                         l->mod->structs[inner_t.id].iter_def > 0)
                            ? l->mod->structs[inner_t.id].iter_def - 1 : -1;
        unsigned loop = label(), have_item = label();
        unsigned have_outer = label(), got_outer = label();
        mark(loop);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_INNER)), have_outer);
        if (inner_def >= 0) {
            Value in = iter_next_option(l, inner_def, cell);
            const RsEnumDef *ied = &l->mod->enums[in.type.id];
            int isome = rs_find_enum_variant(ied, "Some", 4);
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, in), num(isome)), have_item);
            store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
                  op2(OP_AND, flags, num(~(unsigned)ITER_FLAG_INNER)));
            jump(have_outer);
            mark(have_item);
            Value iv = payload(l, in, isome);
            Type ot = type(def->item_type, def->item_sid);
            ITER_SET(iter_option(l, def->option_enum, true,
                                 convert(l, ot, iv)));
        } else {
            jump(have_outer);
        }
        mark(have_outer);
        {
            Value on = iter_next_option(l, def->base1, base);
            const RsEnumDef *oed = &l->mod->enums[on.type.id];
            int osome = rs_find_enum_variant(oed, "Some", 4);
            unsigned got = label();
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, on), num(osome)), got);
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(got);
            Value ov = payload(l, on, osome);
            Value inner_it = iter_call_stateful(l, def, iter_base, ov, true);
            if (inner_def >= 0) {
                uint32_t isz = layout(l, inner_t).size;
                if (isz) {
                    copy_bytes(cell, inner_it.w, isz);
                    Wire fl2 = load(scalar(RS_TY_U32),
                                    offset(iter_base, ITER_OFF_FLAGS), 0);
                    store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
                          op2(OP_OR, fl2, num(ITER_FLAG_INNER)));
                    jump(loop);
                }
            }
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
        }
    } else if (def->kind == RS_ITER_FILTER) {
        Wire base = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        unsigned loop = label(), got = label(), keep = label();
        mark(loop);
        Value next = iter_next_option(l, def->base1, base);
        const RsEnumDef *bed = &l->mod->enums[next.type.id];
        int bsome = rs_find_enum_variant(bed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(bsome)), got);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(got);
        Value item = payload(l, next, bsome);
        Value ok = iter_call_stateful(l, def, iter_base, item, true);
        branch(OP_BRNZ, ok.w, keep);
        jump(loop);
        mark(keep);
        ITER_SET(iter_option(l, def->option_enum, true, item));
    } else if (def->kind == RS_ITER_TAKE_WHILE) {
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        unsigned not_done = label();
        branch(OP_BRZ, op2(OP_AND, flags, num(ITER_FLAG_DONE)), not_done);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(not_done);
        Wire base = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Value next = iter_next_option(l, def->base1, base);
        const RsEnumDef *bed = &l->mod->enums[next.type.id];
        int bsome = rs_find_enum_variant(bed, "Some", 4);
        unsigned got = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(bsome)), got);
        store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags, num(ITER_FLAG_DONE)));
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(got);
        Value item = payload(l, next, bsome);
        Value ok = iter_call_stateful(l, def, iter_base, item, true);
        unsigned keep = label();
        branch(OP_BRNZ, ok.w, keep);
        store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags, num(ITER_FLAG_DONE)));
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(keep);
        ITER_SET(iter_option(l, def->option_enum, true, item));
    } else if (def->kind == RS_ITER_SKIP_WHILE) {
        Wire base = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        unsigned loop = label(), got = label(), keep = label();
        mark(loop);
        Value next = iter_next_option(l, def->base1, base);
        const RsEnumDef *bed = &l->mod->enums[next.type.id];
        int bsome = rs_find_enum_variant(bed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(bsome)), got);
        store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags, num(ITER_FLAG_DONE)));
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(got);
        Value item = payload(l, next, bsome);
        unsigned have_skipped = label();
        branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_DONE)), have_skipped);
        Value ok = iter_call_stateful(l, def, iter_base, item, true);
        branch(OP_BRNZ, ok.w, loop);
        store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags, num(ITER_FLAG_DONE)));
        jump(keep);
        mark(have_skipped);
        mark(keep);
        ITER_SET(iter_option(l, def->option_enum, true, item));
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
    } else if (def->kind == RS_ITER_ZIP) {
        Wire b1p = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire b2p = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_SECOND), 0);
        Value n1 = iter_next_option(l, def->base1, b1p);
        const RsEnumDef *e1 = &l->mod->enums[n1.type.id];
        int some1 = rs_find_enum_variant(e1, "Some", 4);
        unsigned have1 = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, n1), num(some1)), have1);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(have1);
        Value n2 = iter_next_option(l, def->base2, b2p);
        const RsEnumDef *e2 = &l->mod->enums[n2.type.id];
        int some2 = rs_find_enum_variant(e2, "Some", 4);
        unsigned have2 = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, n2), num(some2)), have2);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(have2);
        Value p1 = payload(l, n1, some1);
        Value p2 = payload(l, n2, some2);
        Type tt = type(def->item_type, def->item_sid);
        Layout tl = layout(l, tt);
        Wire tdest = frame(l, tt);
        put(l, tdest, (int)tl.offsets[0], p1);
        put(l, tdest, (int)tl.offsets[1], p2);
        ITER_SET(iter_option(l, def->option_enum, true, value(tt, tdest)));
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
        Wire is_open = op2(OP_AND, flags, num(ITER_FLAG_OPEN));
        unsigned fwd = label(), ret = label();
        branch(OP_BRZ, is_rev, fwd);
        /* reverse: done when cur < lo */
        {
            unsigned have = label();
            branch(OP_BRZ, cmp(CC_LT, cur.w, lo.w), have);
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
            unsigned open_lbl = label();

            branch(OP_BRNZ, is_open, open_lbl);
            set(l, past_b, value(scalar(RS_TY_BOOL), cmp(CC_GE, cur.w, hi.w)));
            jump(past_done);
            mark(incl_lbl);
            set(l, past_b, value(scalar(RS_TY_BOOL), cmp(CC_GT, cur.w, hi.w)));
            jump(past_done);
            mark(open_lbl);
            set(l, past_b, value(scalar(RS_TY_BOOL), num(0)));
            mark(past_done);

            Wire past = get(l, past_b).w;
            unsigned have = label();
            branch(OP_BRZ, past, have);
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
    } else if (def->kind == RS_ITER_EMPTY) {
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
    } else if (def->kind == RS_ITER_REPEAT) {
        Type it = type(def->item_type, def->item_sid);
        Value item = iter_load_value(l, iter_base, ITER_OFF_STATE, it);
        ITER_SET(iter_option(l, def->option_enum, true, item));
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
    } else if (def->kind == RS_ITER_READ_DIR) {
        Wire handle = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Type np[1] = { scalar(RS_TY_PTR) };
        Wire na[1] = { handle };
        Wire ent = call(l, true,
                        runtime_cfrt_fn(l, "cf_rust_readdir_next",
                                        scalar(RS_TY_PTR), np, 1),
                        scalar(RS_TY_PTR), na, 1);
        unsigned empty = label(), have = label();
        branch(OP_BRNZ, ent, empty);
        {
            Value res = iter_fs_dir_result(l, def, ent);
            ITER_SET(iter_option(l, def->option_enum, true, res));
        }
        mark(empty);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
    } else if (def->kind == RS_ITER_SUCCESSORS) {
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        unsigned not_done = label(), started = label(), first = label();
        branch(OP_BRZ, op2(OP_AND, flags, num(ITER_FLAG_DONE)), not_done);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(not_done);
        branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_STARTED)), started);
        jump(first);
        mark(started);
        {
            Type it = type(def->item_type, def->item_sid);
            Value cur = iter_load_value(l, iter_base, ITER_OFF_STATE, it);
            Value mapped = iter_call_stateful(l, def, iter_base, cur, true);
            if (mapped.type.id != def->option_enum)
                mapped = iter_convert_option(l, mapped, def->option_enum);
            const RsEnumDef *med = &l->mod->enums[mapped.type.id];
            int msome = rs_find_enum_variant(med, "Some", 4);
            unsigned got = label();
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, mapped), num(msome)), got);
            store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
                  op2(OP_OR, flags, num(ITER_FLAG_STARTED | ITER_FLAG_DONE)));
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(got);
            Value out = payload(l, mapped, msome);
            iter_store_value(l, iter_base, ITER_OFF_STATE, it, out);
            ITER_SET(iter_option(l, def->option_enum, true, out));
        }
        mark(first);
        store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags, num(ITER_FLAG_STARTED)));
        {
            Type it = type(def->item_type, def->item_sid);
            Value cur = iter_load_value(l, iter_base, ITER_OFF_STATE, it);
            ITER_SET(iter_option(l, def->option_enum, true, cur));
        }
    } else if (def->kind == RS_ITER_FROM_FN) {
        if (def->fn_idx >= 0 && (size_t)def->fn_idx < l->mod->fn_count) {
            Value opt = iter_call_stateful(l, def, iter_base, unit(), false);
            if (opt.type.id != def->option_enum)
                opt = iter_convert_option(l, opt, def->option_enum);
            ITER_SET(opt);
        } else {
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
        }
    } else if (def->kind == RS_ITER_REPEAT_WITH) {
        if (def->fn_idx >= 0 && (size_t)def->fn_idx < l->mod->fn_count) {
            Value item = iter_call_stateful(l, def, iter_base, unit(), false);
            Type it = type(def->item_type, def->item_sid);
            if (!rs_type_is_unresolved(it.kind))
                item = convert(l, it, item);
            ITER_SET(iter_option(l, def->option_enum, true, item));
        } else {
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
        }
    } else if (def->kind == RS_ITER_USER) {
        if (def->fn_idx >= 0 && (size_t)def->fn_idx < l->mod->fn_count) {
            Wire argv[1] = { iter_base };
            Value opt = call_fn_value(l, def->fn_idx,
                                      type(RS_TY_ENUM, def->option_enum),
                                      argv, 1);
            if (opt.type.id != def->option_enum)
                opt = iter_convert_option(l, opt, def->option_enum);
            ITER_SET(opt);
        } else {
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
        }
    } else if (def->kind == RS_ITER_ABSTRACT) {
        Wire desc = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_DESC), 0);
        for (size_t di = 0; di < l->mod->iter_count; di++) {
            if ((int)di == iter_def_id) continue;
            bool conc = iter_def_is_concrete(l->mod, (int)di);
            bool comp = conc && iter_item_compatible(l, &l->mod->iters[di], def);
            if (!comp) continue;
            const RsIterDef *cd = &l->mod->iters[di];
            if (cd->fn_idx >= 0 && (size_t)cd->fn_idx < l->mod->fn_count) {
                const RsFn *cdf = &l->mod->fns[cd->fn_idx];
                if (cdf->is_test) continue;
                if (l->fn_core[cd->fn_idx] < 0) {
                    if (rs_module_crate_active(cdf->module_id)) continue;
                    if (!rs_module_crate_in_lower_deps(cdf->module_id)) continue;
                }
            }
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
    return get(l, result);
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
        Value v = convert(l, t, get(l, l->locals[li]));
        iter_store_value(l, dest, ITER_OFF_CAPS + (unsigned)j * ITER_CAP_STRIDE, t, v);
    }
}

static Value iter_next_back_option(Lower *l, int iter_def_id, Wire iter_base) {
    if (iter_def_id < 0 || (size_t)iter_def_id >= l->mod->iter_count)
        return unit();
    const RsIterDef *def = &l->mod->iters[iter_def_id];
    Binding result = temporary(l, type(RS_TY_ENUM, def->option_enum));
    unsigned end = label();
#define ITERB_SET(v) do { set(l, result, (v)); jump(end); } while (0)
    if (def->kind == RS_ITER_SLICE) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire len = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LEN), 0);
        Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        Wire backc = mux(cmp(CC_NE, op2(OP_AND, flags, num(ITER_FLAG_BACKINIT)), num(0)),
                         load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_SECOND), 0),
                         num(0));
        unsigned empty = label(), rev_lbl = label(), fwd_lbl = label(), have = label();
        branch(OP_BRNZ, cmp(CC_GE, op2(OP_ADD, pos, backc), len), empty);
        branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_REV)), rev_lbl);
        jump(fwd_lbl);
        mark(rev_lbl);
        /* Reversed: next_back takes from the front; SECOND counts those. */
        store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_SECOND), 0,
              op2(OP_ADD, backc, num(1)));
        store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags, num(ITER_FLAG_BACKINIT)));
        {
            Type elem = type(def->base_elem_type, def->base_elem_sid);
            Value item;
            if (def->item_type == RS_TY_PTR && def->item_sid >= 0 &&
                (size_t)def->item_sid < l->mod->ptr_count &&
                l->mod->ptrs[def->item_sid].elem_type == elem.kind &&
                l->mod->ptrs[def->item_sid].elem_struct_id == elem.id)
                item = value(type(def->item_type, def->item_sid),
                             indexed(l, ptr, elem, backc));
            else
                item = fetch(l, elem, indexed(l, ptr, elem, backc), 0);
            ITERB_SET(iter_option(l, def->option_enum, true, item));
        }
        mark(fwd_lbl);
        store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_SECOND), 0,
              op2(OP_ADD, backc, num(1)));
        store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags, num(ITER_FLAG_BACKINIT)));
        {
            Wire idxb = op2(OP_SUB, op2(OP_SUB, len, num(1)), backc);
            Type elem = type(def->base_elem_type, def->base_elem_sid);
            Value item;
            if (def->item_type == RS_TY_PTR && def->item_sid >= 0 &&
                (size_t)def->item_sid < l->mod->ptr_count &&
                l->mod->ptrs[def->item_sid].elem_type == elem.kind &&
                l->mod->ptrs[def->item_sid].elem_struct_id == elem.id)
                item = value(type(def->item_type, def->item_sid),
                             indexed(l, ptr, elem, idxb));
            else
                item = fetch(l, elem, indexed(l, ptr, elem, idxb), 0);
            ITERB_SET(iter_option(l, def->option_enum, true, item));
        }
        mark(empty);
        ITERB_SET(iter_option(l, def->option_enum, false, unit()));
    } else if (def->kind == RS_ITER_RANGE) {
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        Type it = type(def->item_type, def->item_sid);
        Value cur = iter_load_value(l, iter_base, ITER_OFF_POS, it);
        Value lo = iter_load_value(l, iter_base, ITER_OFF_STATE, it);
        Value hi = iter_load_value(l, iter_base, ITER_OFF_SECOND, it);
        Wire is_rev = op2(OP_AND, flags, num(ITER_FLAG_REV));
        Wire is_incl = op2(OP_AND, flags, num(ITER_FLAG_INCL));
        unsigned fwd = label(), rev_lbl = label();
        branch(OP_BRNZ, is_rev, rev_lbl);
        jump(fwd);
        mark(rev_lbl);
        {
            /* Reversed range: next_back takes the low end (STATE). */
            unsigned have = label();
            branch(OP_BRNZ, cmp(CC_GT, lo.w, cur.w), have);
            ITERB_SET(iter_option(l, def->option_enum, false, unit()));
            mark(have);
            Value nv = convert(l, it, binary(l, RS_BIN_ADD, lo, value(it, num(1))));
            iter_store_value(l, iter_base, ITER_OFF_STATE, it, nv);
            ITERB_SET(iter_option(l, def->option_enum, true, lo));
        }
        mark(fwd);
        {
            /* Forward range: back cursor lives in CAPS (flag-gated). */
            Binding backv = temporary(l, it);
            unsigned have = label(), init_lbl = label(), incl_lbl = label(), done_lbl = label();
            branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_BACKINIT)), have);
            jump(init_lbl);
            mark(have);
            set(l, backv, iter_load_value(l, iter_base, ITER_OFF_CAPS, it));
            jump(done_lbl);
            mark(init_lbl);
            branch(OP_BRNZ, is_incl, incl_lbl);
            set(l, backv, convert(l, it, binary(l, RS_BIN_SUB, hi, value(it, num(1)))));
            jump(done_lbl);
            mark(incl_lbl);
            set(l, backv, hi);
            mark(done_lbl);
            unsigned past = label();
            branch(OP_BRNZ, cmp(CC_LT, get(l, backv).w, cur.w), past);
            Value nv = convert(l, it, binary(l, RS_BIN_SUB, get(l, backv), value(it, num(1))));
            iter_store_value(l, iter_base, ITER_OFF_CAPS, it, nv);
            store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
                  op2(OP_OR, flags, num(ITER_FLAG_BACKINIT)));
            ITERB_SET(iter_option(l, def->option_enum, true, get(l, backv)));
            mark(past);
            ITERB_SET(iter_option(l, def->option_enum, false, unit()));
        }
    } else if (def->kind == RS_ITER_ENUMERATE && def->base1 >= 0) {
        Wire inner = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Value next = iter_next_back_option(l, def->base1, inner);
        const RsEnumDef *bed = &l->mod->enums[next.type.id];
        int bsome = rs_find_enum_variant(bed, "Some", 4);
        unsigned got = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(bsome)), got);
        ITERB_SET(iter_option(l, def->option_enum, false, unit()));
        mark(got);
        Wire idx2;
        const RsIterDef *bdef = &l->mod->iters[def->base1];
        if (bdef->kind == RS_ITER_SLICE) {
            Wire blen = load(scalar(RS_TY_USIZE), offset(inner, ITER_OFF_LEN), 0);
            Wire bflags = load(scalar(RS_TY_U32), offset(inner, ITER_OFF_FLAGS), 0);
            Wire backc2 = mux(cmp(CC_NE, op2(OP_AND, bflags, num(ITER_FLAG_BACKINIT)), num(0)),
                              load(scalar(RS_TY_USIZE), offset(inner, ITER_OFF_SECOND), 0),
                              num(0));
            idx2 = op2(OP_SUB, blen, backc2);
        } else {
            idx2 = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
        }
        Value item = payload(l, next, bsome);
        Type tt = type(def->item_type, def->item_sid);
        const RsTupleDef *td = &l->mod->tuples[def->item_sid];
        Layout tl = layout(l, tt);
        Wire dest = frame(l, tt);
        put(l, dest, (int)tl.offsets[0], value(scalar(RS_TY_USIZE), idx2));
        put(l, dest, (int)tl.offsets[1], convert(l, tuple_elem_type(td, 1), item));
        ITERB_SET(iter_option(l, def->option_enum, true, value(tt, dest)));
    } else if ((def->kind == RS_ITER_TAKE || def->kind == RS_ITER_SKIP ||
                def->kind == RS_ITER_FLATTEN) && def->base1 >= 0) {
        Wire inner = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        if (def->kind == RS_ITER_TAKE) {
            Wire pos = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0);
            Wire limit = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_STATE), 0);
            unsigned done2 = label();
            branch(OP_BRNZ, cmp(CC_GE, pos, limit), done2);
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0,
                  op2(OP_ADD, pos, num(1)));
            jump(end);
            mark(done2);
            ITERB_SET(iter_option(l, def->option_enum, false, unit()));
        }
        {
            Value next = iter_next_back_option(l, def->base1, inner);
            const RsEnumDef *bed = &l->mod->enums[next.type.id];
            int bsome = rs_find_enum_variant(bed, "Some", 4);
            unsigned got = label();
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(bsome)), got);
            ITERB_SET(iter_option(l, def->option_enum, false, unit()));
            mark(got);
            Value item = payload(l, next, bsome);
            Type ot = type(def->item_type, def->item_sid);
            ITERB_SET(iter_option(l, def->option_enum, true, convert(l, ot, item)));
        }
    } else {
        ITERB_SET(iter_option(l, def->option_enum, false, unit()));
    }
    mark(end);
    return get(l, result);
#undef ITERB_SET
}

static void string_append_bytes(Lower *l, Value a, Wire adata, Wire alen);

static Wire iter_len_from_frame(Lower *l, int def_id, Wire fp) {
    if (def_id < 0 || (size_t)def_id >= l->mod->iter_count) return num(0);
    const RsIterDef *d = &l->mod->iters[def_id];
    if (d->kind == RS_ITER_SPLIT_WS) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(fp, ITER_OFF_PTR), 0);
        Wire blen = load(scalar(RS_TY_USIZE), offset(fp, ITER_OFF_LEN), 0);
        Type cp[2] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
        Wire ca[2] = { ptr, blen };
        return call(l, true,
                    runtime_cfrt_fn(l, "cf_rust_str_count_words",
                                    scalar(RS_TY_USIZE), cp, 2),
                    scalar(RS_TY_USIZE), ca, 2);
    }
    if (d->kind == RS_ITER_CHARS) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(fp, ITER_OFF_PTR), 0);
        Wire blen = load(scalar(RS_TY_USIZE), offset(fp, ITER_OFF_LEN), 0);
        Binding i = temporary(l, scalar(RS_TY_USIZE));
        Binding cnt = temporary(l, scalar(RS_TY_USIZE));
        set(l, i, value(scalar(RS_TY_USIZE), num(0)));
        set(l, cnt, value(scalar(RS_TY_USIZE), num(0)));
        unsigned lp = label(), done = label();
        mark(lp);
        branch(OP_BRNZ, cmp(CC_GE, get(l, i).w, blen), done);
        Wire b = convert(l, scalar(RS_TY_U32),
                         value(scalar(RS_TY_U8),
                               load(scalar(RS_TY_U8),
                                    op2(OP_ADD, ptr, get(l, i).w), 0))).w;
        Wire is_start = cmp(CC_NE, op2(OP_AND, b, num(0xC0)), num(0x80));
        set(l, cnt, value(scalar(RS_TY_USIZE),
                          op2(OP_ADD, get(l, cnt).w,
                              mux(is_start, num(1), num(0)))));
        set(l, i, value(scalar(RS_TY_USIZE),
                        op2(OP_ADD, get(l, i).w, num(1))));
        jump(lp);
        mark(done);
        return get(l, cnt).w;
    }
    if (d->kind == RS_ITER_SPLIT_PAT || d->kind == RS_ITER_MATCH_INDICES ||
        d->kind == RS_ITER_CHUNK || d->kind == RS_ITER_FLAT_MAP ||
        d->kind == RS_ITER_SUCCESSORS || d->kind == RS_ITER_FROM_FN ||
        d->kind == RS_ITER_ONCE || d->kind == RS_ITER_EMPTY) {
        Type rt = type(RS_TY_STRUCT, d->struct_id);
        uint32_t rsz = layout(l, rt).size;
        Wire tmp;
        if (d->kind == RS_ITER_FLAT_MAP)
            tmp = iter_clone_flatmap_state(l, d, fp);
        else {
            tmp = stack_bytes(l, rsz ? rsz : 8, 8);
            copy_bytes(tmp, fp, rsz);
        }
        Binding cnt = temporary(l, scalar(RS_TY_USIZE));
        set(l, cnt, value(scalar(RS_TY_USIZE), num(0)));
        unsigned lp = label(), have = label(), done = label();
        mark(lp);
        Value n = iter_next_option(l, def_id, tmp);
        const RsEnumDef *ed = &l->mod->enums[n.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, n), num(some_v)), have);
        jump(done);
        mark(have);
        set(l, cnt, value(scalar(RS_TY_USIZE),
                          op2(OP_ADD, get(l, cnt).w, num(1))));
        jump(lp);
        mark(done);
        return get(l, cnt).w;
    }
    return load(scalar(RS_TY_USIZE), offset(fp, ITER_OFF_LEN), 0);
}

static Value iter_method(Lower *l, const RsExpr *e, Value recv, const RsExprList *args) {
    const char *name = e->u.method_call.name;
    size_t len = e->u.method_call.name_len;
    int recv_sid = recv.type.id;
    {
        RsTypeKind rk2 = recv.type.kind;
        for (int rd = 0; rd < 4 && rk2 == RS_TY_PTR && recv_sid >= 0 &&
                            (size_t)recv_sid < l->mod->ptr_count &&
                            l->mod->ptrs[recv_sid].elem_type == RS_TY_STRUCT &&
                            l->mod->ptrs[recv_sid].elem_struct_id >= 0; rd++) {
            recv_sid = l->mod->ptrs[recv_sid].elem_struct_id;
            rk2 = RS_TY_STRUCT;
        }
    }
    int recv_def_id = (recv_sid >= 0 && (size_t)recv_sid < l->mod->struct_count)
                          ? l->mod->structs[recv_sid].iter_def - 1 : -1;
    if (recv_def_id < 0) {
        /* The receiver is not an iterator struct (often a bare slice or a
         * scalar range). Adapter methods that only change iteration
         * orientation are identities for our representation. */
        if (!args->count &&
            (named(name, len, "rev") || named(name, len, "by_ref") ||
             named(name, len, "copied") || named(name, len, "cloned")))
            return recv;
        return default_value(l, expr_type(e));
    }
    int sid = e->struct_id;
    int def_id = e->type == RS_TY_STRUCT
                     ? l->mod->structs[sid].iter_def - 1 : recv_def_id;
    const RsIterDef *def = &l->mod->iters[def_id];
    const RsIterDef *rdef = &l->mod->iters[recv_def_id];
    if (named(name, len, "clone") && !args->count)
        return recv;
    if (named(name, len, "by_ref") && !args->count)
        return recv;
    if ((named(name, len, "copied") || named(name, len, "cloned")) && !args->count)
        return recv;
    if ((named(name, len, "take") || named(name, len, "skip")) && args->count == 1 &&
        (def->kind == RS_ITER_TAKE || def->kind == RS_ITER_SKIP)) {
        Type rt = type(RS_TY_STRUCT, sid);
        Wire dest = frame(l, rt);
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
              num((uint64_t)def_id + 1));
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        Value arg = convert(l, scalar(RS_TY_USIZE), expression(l, args->items[0]));
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_STATE), 0, arg.w);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
        Wire inner_len = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
        Wire out_len;
        if (def->kind == RS_ITER_TAKE)
            out_len = mux(cmp(CC_LT, arg.w, inner_len), arg.w, inner_len);
        else {
            Wire rem = op2(OP_SUB, inner_len, arg.w);
            out_len = mux(cmp(CC_GT, arg.w, inner_len), num(0), rem);
        }
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, out_len);
        return value(rt, dest);
    }
    if (named(name, len, "step_by") && args->count == 1 &&
        def->kind == RS_ITER_STEP) {
        Type rt = type(RS_TY_STRUCT, sid);
        Wire dest = frame(l, rt);
        Value step = convert(l, scalar(RS_TY_USIZE),
                             expression(l, args->items[0]));
        Wire stepv = mux(cmp(CC_NE, step.w, num(0)), step.w, num(1));
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
              num((uint64_t)def_id + 1));
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_STATE), 0, stepv);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
        return value(rt, dest);
    }
    if (named(name, len, "flatten") && !args->count) {
        Type rt = type(RS_TY_STRUCT, sid);
        Wire dest = frame(l, rt);
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
              num((uint64_t)def_id + 1));
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
        return value(rt, dest);
    }
    if (named(name, len, "enumerate") && !args->count &&
        def->kind == RS_ITER_ENUMERATE) {
        Type rt = type(RS_TY_STRUCT, sid);
        Wire dest = frame(l, rt);
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
              num((uint64_t)def_id + 1));
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0,
              load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0));
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
        return value(rt, dest);
    }
    if (named(name, len, "rev") && !args->count) {
        Wire flags = load(scalar(RS_TY_U32), offset(recv.w, ITER_OFF_FLAGS), 0);
        Wire is_rev = op2(OP_AND, flags, num(ITER_FLAG_REV));
        unsigned was_rev = label(), was_fwd = label(), done = label();
        branch(OP_BRNZ, is_rev, was_rev);
        jump(was_fwd);
        mark(was_rev);
        store(scalar(RS_TY_U32), offset(recv.w, ITER_OFF_FLAGS), 0,
              op2(OP_AND, flags, num(~(unsigned)ITER_FLAG_REV)));
        if (def->kind == RS_ITER_RANGE) {
            Type it = type(def->item_type, def->item_sid);
            Value lo = iter_load_value(l, recv.w, ITER_OFF_STATE, it);
            iter_store_value(l, recv.w, ITER_OFF_POS, it, lo);
        } else if (def->kind == RS_ITER_SPLIT_PAT ||
                   def->kind == RS_ITER_MATCH_INDICES) {
            store(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_POS), 0, num(0));
            store(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_MEND), 0, num(0));
        } else {
            store(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_POS), 0, num(0));
        }
        jump(done);
        mark(was_fwd);
        store(scalar(RS_TY_U32), offset(recv.w, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags, num(ITER_FLAG_REV)));
        if (def->kind == RS_ITER_RANGE) {
            Type it = type(def->item_type, def->item_sid);
            Value hi = iter_load_value(l, recv.w, ITER_OFF_SECOND, it);
            bool incl = (flags & ITER_FLAG_INCL) != 0;
            Value start = incl ? hi : binary(l, RS_BIN_SUB, hi, value(it, num(1)));
            iter_store_value(l, recv.w, ITER_OFF_POS, it, start);
        } else if (def->kind == RS_ITER_MAP_ENTRIES ||
                   def->kind == RS_ITER_SLICE ||
                   def->kind == RS_ITER_STEP ||
                   def->kind == RS_ITER_CHUNK) {
            store(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_POS), 0, num(0));
        } else if (def->kind == RS_ITER_SPLIT_PAT ||
                   def->kind == RS_ITER_MATCH_INDICES) {
            Wire len = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
            store(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_POS), 0, len);
            store(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_MEND), 0, num(0));
        } else {
            Wire len = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
            store(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_POS), 0, len);
        }
        mark(done);
        return recv;
    }
    if (named(name, len, "collect") && !args->count) {
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
        {
            /* collect() into Option<Vec<U>>/Result<Vec<U>,E>: unwrap
             * each item, fail short-circuit on the first None/Err. */
            Type rt9 = expr_type(e);
            if (rt9.kind == RS_TY_ENUM && rt9.id >= 0 &&
                (size_t)rt9.id < l->mod->enum_count &&
                rdef->item_type == RS_TY_ENUM) {
                const RsEnumDef *red9 = &l->mod->enums[rt9.id];
                int ok9 = rs_find_enum_variant(red9, "Some", 4);
                if (ok9 < 0) ok9 = rs_find_enum_variant(red9, "Ok", 2);
                int err9 = rs_find_enum_variant(red9, "None", 4);
                if (err9 < 0) err9 = rs_find_enum_variant(red9, "Err", 3);
                if (ok9 >= 0 && err9 >= 0 && red9->variants[ok9].has_payload) {
                    Type vpt9 = variant_type(&red9->variants[ok9]);
                    Type vet9;
                    if (vpt9.kind == RS_TY_STRUCT && lower_vec_info(l, vpt9, &vet9)) {
                        Type et9 = vet9;
                        Wire dest9 = frame(l, vpt9);
                        Wire count9 = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
                        vec_init_field(l, dest9, et9, count9);
                        Binding result9 = temporary(l, rt9);
                        unsigned loop9 = label(), have9 = label(), fail9 = label(), exh9 = label(), done9 = label();
                        mark(loop9);
                        Value next9 = iter_next_option(l, recv_def_id, recv.w);
                        const RsEnumDef *ned9 = &l->mod->enums[next9.type.id];
                        int nsome9 = rs_find_enum_variant(ned9, "Some", 4);
                        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next9), num(nsome9)), have9);
                        jump(exh9);
                        mark(have9);
                        Value item9 = payload(l, next9, nsome9);
                        const RsEnumDef *ied9 = &l->mod->enums[item9.type.id];
                        int isome9 = rs_find_enum_variant(ied9, "Some", 4);
                        if (isome9 < 0) isome9 = rs_find_enum_variant(ied9, "Ok", 2);
                        int inone9 = rs_find_enum_variant(ied9, "None", 4);
                        if (inone9 < 0) inone9 = rs_find_enum_variant(ied9, "Err", 3);
                        branch(OP_BRNZ, cmp(CC_EQ, tag(l, item9), num(inone9)), fail9);
                        {
                            Value pv9 = payload(l, item9, isome9);
                            unsigned esz9 = layout(l, et9).size ? layout(l, et9).size : 1;
                            Wire tsz9 = num((int64_t)esz9);
                            Wire tmpf9 = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                              scalar(RS_TY_PTR), &tsz9, 1);
                            put(l, tmpf9, 0, convert(l, et9, pv9));
                            Wire pargs9[3] = { dest9, num((int64_t)esz9), tmpf9 };
                            (void)vec_cfrt_call(l, "cf_vec_push", scalar(RS_TY_VOID), pargs9, 3);
                        }
                        jump(loop9);
                        mark(fail9);
                        {
                            Wire nf9 = frame(l, rt9);
                            tag_store(l, nf9, rt9, num(err9));
                            set(l, result9, value(rt9, nf9));
                        }
                        jump(done9);
                        mark(exh9);
                        {
                            Wire sf9 = frame(l, rt9);
                            tag_store(l, sf9, rt9, num(ok9));
                            put(l, sf9, (int)layout(l, rt9).offsets[0], value(vpt9, dest9));
                            set(l, result9, value(rt9, sf9));
                        }
                        jump(done9);
                        mark(done9);
                        return get(l, result9);
                    }
                }
            }
        }
        Type vt = type(RS_TY_STRUCT, sid);
        Type et = type(rdef->item_type, rdef->item_sid);
        Wire count = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
        if (sid >= 0 && (size_t)sid < l->mod->struct_count &&
            lower_struct_is_string_like(&l->mod->structs[sid]) &&
            (rdef->item_type == RS_TY_CHAR || rdef->item_type == RS_TY_U8 ||
             rdef->item_type == RS_TY_SLICE)) {
            Wire dest = frame(l, vt);
            copy_bytes(dest, WIRE_NONE, layout(l, vt).size);
            Value sval = value(vt, dest);
            unsigned loop = label(), have = label(), done = label();
            mark(loop);
            Value next = iter_next_option(l, recv_def_id, recv.w);
            const RsEnumDef *sed = &l->mod->enums[next.type.id];
            int some_v = rs_find_enum_variant(sed, "Some", 4);
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
            jump(done);
            mark(have);
            {
                Value item = payload(l, next, some_v);
                if (item.type.kind == RS_TY_CHAR) {
                    Wire tmp = stack_bytes(l, 4, 1);
                    Type ep[2] = { scalar(RS_TY_U32), scalar(RS_TY_PTR) };
                    Wire cp = convert(l, scalar(RS_TY_U32), item).w;
                    Wire ea[2] = { cp, tmp };
                    Wire n = call(l, true,
                                  runtime_cfrt_fn(l, "cf_rust_char_encode",
                                                  scalar(RS_TY_I32), ep, 2),
                                  scalar(RS_TY_I32), ea, 2);
                    string_append_bytes(l, sval, tmp,
                                        convert(l, scalar(RS_TY_USIZE),
                                               value(scalar(RS_TY_I32), n)).w);
                } else if (item.type.kind == RS_TY_U8) {
                    Wire tmp = stack_bytes(l, 1, 1);
                    store(scalar(RS_TY_U8), tmp, 0,
                          convert(l, scalar(RS_TY_U8), item).w);
                    string_append_bytes(l, sval, tmp, num(1));
                } else {
                    Wire d = item.w, n = item.hi;
                    if (item.type.kind == RS_TY_PTR) {
                        Wire tmp = frame(l, scalar(RS_TY_U8));
                        put(l, tmp, 0, item);
                        Value sv2 = fetch(l, scalar(RS_TY_U8), tmp, 0);
                        d = sv2.w;
                        n = num(1);
                    }
                    string_append_bytes(l, sval, d, n);
                }
            }
            jump(loop);
            mark(done);
            return value(vt, dest);
        }
        Type vet;
        if (lower_vec_info(l, vt, &vet)) {
            Wire dest = frame(l, vt);
            /* Placeholder Vec<_> instance: template arg unresolved,
             * keep the iterator item type instead. */
            if (!rs_type_is_unresolved(vet.kind)) et = vet;
            vec_init_field(l, dest, et, count);
            if (rdef->kind == RS_ITER_RANGE) {
                /* Collect in C: the equivalent IR loop lags one
                 * iteration behind under flop promotion of the
                 * iterator state slots. */
                Type it = et;
                unsigned esz3 = layout(l, et).size ? layout(l, et).size : 1;
                if (esz3 <= 8) {
                    Value lov = iter_load_value(l, recv.w, ITER_OFF_POS, it);
                    Value hiv = iter_load_value(l, recv.w, ITER_OFF_SECOND, it);
                    Wire infl = load(scalar(RS_TY_U32),
                                     offset(recv.w, ITER_OFF_FLAGS), 0);
                    Wire is_incl = cmp(CC_NE, op2(OP_AND, infl, num(ITER_FLAG_INCL)), num(0));
                    Type cparms[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                                       scalar(RS_TY_U64), scalar(RS_TY_U64),
                                       scalar(RS_TY_I32) };
                    Wire cargs[5] = { dest, num((int64_t)esz3),
                                      convert(l, scalar(RS_TY_U64), lov).w,
                                      convert(l, scalar(RS_TY_U64), hiv).w,
                                      is_incl };
                    (void)call(l, true,
                               runtime_cfrt_fn(l, "cf_rust_collect_range",
                                               scalar(RS_TY_VOID), cparms, 5),
                               scalar(RS_TY_VOID), cargs, 5);
                    store(scalar(RS_TY_U32), offset(recv.w, ITER_OFF_FLAGS), 0,
                          op2(OP_OR, infl, num(ITER_FLAG_DONE)));
                    return value(vt, dest);
                }
            }
            unsigned loop = label(), have = label(), done = label();
            mark(loop);
            Value next = iter_next_option(l, recv_def_id, recv.w);
            const RsEnumDef *ed = &l->mod->enums[next.type.id];
            int some_v = rs_find_enum_variant(ed, "Some", 4);
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
            jump(done);
            mark(have);
            {
                /* Push via a heap temp: scalar push_bits can lag one
                 * iteration behind the payload load when the loop is
                 * optimizer-promoted; heap memory cannot be promoted. */
                Value item = payload(l, next, some_v);
                unsigned esz2 = layout(l, et).size ? layout(l, et).size : 1;
                Wire tsz2 = num((int64_t)esz2);
                Wire tmpf = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                 scalar(RS_TY_PTR), &tsz2, 1);
                put(l, tmpf, 0, convert(l, et, item));
                Wire pargs[3] = { dest, num((int64_t)esz2), tmpf };
                (void)vec_cfrt_call(l, "cf_vec_push", scalar(RS_TY_VOID), pargs, 3);
            }
            jump(loop);
            mark(done);
            return value(vt, dest);
        }
        unsigned esz = layout(l, et).size;
        if (!esz) esz = 1;
        Wire bytes = op2(OP_MUL, count, num(esz));
        Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                        scalar(RS_TY_PTR), &bytes, 1);
        Binding idx = temporary(l, scalar(RS_TY_USIZE));
        set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop = label(), have = label(), done = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        jump(done);
        mark(have);
        Value item = payload(l, next, some_v);
        Wire addr = indexed(l, mem, et, get(l, idx).w);
        put(l, addr, 0, convert(l, et, item));
        set(l, idx, value(scalar(RS_TY_USIZE),
                          op2(OP_ADD, get(l, idx).w, num(1))));
        jump(loop);
        mark(done);
        Wire dest = frame(l, vt);
        store(scalar(RS_TY_PTR), dest, 0, mem);
        return value(vt, dest);
    }
    if (named(name, len, "len") && !args->count) {
        if (def->kind == RS_ITER_READ_DIR) {
            Wire handle = load(scalar(RS_TY_PTR),
                               offset(recv.w, ITER_OFF_PTR), 0);
            Type lp[1] = { scalar(RS_TY_PTR) };
            Wire la[1] = { handle };
            Wire cnt = call(l, true,
                            runtime_cfrt_fn(l, "cf_rust_readdir_len",
                                            scalar(RS_TY_USIZE), lp, 1),
                            scalar(RS_TY_USIZE), la, 1);
            return value(scalar(RS_TY_USIZE), cnt);
        }
        if (def->kind == RS_ITER_ENUMERATE) {
            if (def->base1 < 0)
                return value(scalar(RS_TY_USIZE),
                             load(scalar(RS_TY_USIZE),
                                  offset(recv.w, ITER_OFF_LEN), 0));
            Wire inner = load(scalar(RS_TY_PTR),
                              offset(recv.w, ITER_OFF_PTR), 0);
            return value(scalar(RS_TY_USIZE),
                         iter_len_from_frame(l, def->base1, inner));
        }
        if (def->kind == RS_ITER_SPLIT_WS) {
            Wire ptr = load(scalar(RS_TY_PTR), offset(recv.w, ITER_OFF_PTR), 0);
            Wire blen = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
            Type cp[2] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
            Wire ca[2] = { ptr, blen };
            Wire cnt = call(l, true,
                            runtime_cfrt_fn(l, "cf_rust_str_count_words",
                                            scalar(RS_TY_USIZE), cp, 2),
                            scalar(RS_TY_USIZE), ca, 2);
            return value(scalar(RS_TY_USIZE), cnt);
        }
        if (def->kind == RS_ITER_CHARS) {
            Wire ptr = load(scalar(RS_TY_PTR), offset(recv.w, ITER_OFF_PTR), 0);
            Wire blen = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
            Binding i = temporary(l, scalar(RS_TY_USIZE));
            Binding cnt = temporary(l, scalar(RS_TY_USIZE));
            set(l, i, value(scalar(RS_TY_USIZE), num(0)));
            set(l, cnt, value(scalar(RS_TY_USIZE), num(0)));
            unsigned lp = label(), done = label();
            mark(lp);
            branch(OP_BRNZ, cmp(CC_GE, get(l, i).w, blen), done);
            Wire b = convert(l, scalar(RS_TY_U32),
                value(scalar(RS_TY_U8), load(scalar(RS_TY_U8),
                    op2(OP_ADD, ptr, get(l, i).w), 0))).w;
            Wire is_start = cmp(CC_NE, op2(OP_AND, b, num(0xC0)), num(0x80));
            set(l, cnt, value(scalar(RS_TY_USIZE),
                op2(OP_ADD, get(l, cnt).w,
                    mux(is_start, num(1), num(0)))));
            set(l, i, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, i).w, num(1))));
            jump(lp);
            mark(done);
            return get(l, cnt);
        }
        if (def->kind == RS_ITER_SPLIT_PAT ||
            def->kind == RS_ITER_MATCH_INDICES ||
            def->kind == RS_ITER_CHUNK || def->kind == RS_ITER_FLAT_MAP ||
            def->kind == RS_ITER_SUCCESSORS || def->kind == RS_ITER_FROM_FN ||
            def->kind == RS_ITER_ONCE || def->kind == RS_ITER_EMPTY) {
            Type rt = recv.type;
            uint32_t rsz = layout(l, rt).size;
            Wire tmp;
            if (def->kind == RS_ITER_FLAT_MAP)
                tmp = iter_clone_flatmap_state(l, def, recv.w);
            else {
                tmp = stack_bytes(l, rsz ? rsz : 8, 8);
                copy_bytes(tmp, recv.w, rsz);
            }
            Binding cnt = temporary(l, scalar(RS_TY_USIZE));
            set(l, cnt, value(scalar(RS_TY_USIZE), num(0)));
            unsigned lp = label(), have = label(), done = label();
            mark(lp);
            {
                Value n = iter_next_option(l, recv_def_id, tmp);
                const RsEnumDef *ed = &l->mod->enums[n.type.id];
                int some_v = rs_find_enum_variant(ed, "Some", 4);
                branch(OP_BRNZ, cmp(CC_EQ, tag(l, n), num(some_v)), have);
                jump(done);
                mark(have);
            }
            set(l, cnt, value(scalar(RS_TY_USIZE),
                              op2(OP_ADD, get(l, cnt).w, num(1))));
            jump(lp);
            mark(done);
            return get(l, cnt);
        }
        if (def->kind == RS_ITER_STEP) {
            int bid = def->base1;
            if (bid >= 0 && (size_t)bid < l->mod->iter_count &&
                l->mod->iters[bid].kind == RS_ITER_SLICE) {
                Wire inner = load(scalar(RS_TY_PTR), offset(recv.w, ITER_OFF_PTR), 0);
                Wire ilen = load(scalar(RS_TY_USIZE), offset(inner, ITER_OFF_LEN), 0);
                Wire stepw = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_STATE), 0);
                Wire stepv = mux(cmp(CC_NE, stepw, num(0)), stepw, num(1));
                Wire cnt = op2(OP_UDIV, op2(OP_ADD, ilen,
                                            op2(OP_SUB, stepv, num(1))), stepv);
                return value(scalar(RS_TY_USIZE), cnt);
            }
        }
        Wire n = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
        return value(scalar(RS_TY_USIZE), n);
    }
    if (named(name, len, "count") && !args->count) {
        Binding n = temporary(l, scalar(RS_TY_USIZE));
        set(l, n, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop = label(), have = label(), done = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        jump(done);
        mark(have);
        set(l, n, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, n).w, num(1))));
        jump(loop);
        mark(done);
        return get(l, n);
    }
    if ((named(name, len, "sum") || named(name, len, "product")) && !args->count) {
        bool is_sum = named(name, len, "sum");
        Type rt = expr_type(e);
        /* Memory-backed accumulator: flop-promoted slots lag
         * one iteration across the loop back-edge. */
        Wire accsz9 = num((int64_t)(layout(l, rt).size ? layout(l, rt).size : 8));
        Wire accw9 = call(l, true, runtime_alloc_fn("malloc", 1, true),
                            scalar(RS_TY_PTR), &accsz9, 1);
        if (is_sum)
            put(l, accw9, 0, zero_value(l, rt));
        else if (fp(rt))
            put(l, accw9, 0, convert(l, rt, value(scalar(RS_TY_I64), num(1))));
        else
            put(l, accw9, 0, value(rt, num(1)));
        unsigned loop = label(), have = label(), done = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        jump(done);
        mark(have);
        Value item = payload(l, next, some_v);
        Value iv = convert(l, rt, item);
        Value nv = binary(l, is_sum ? RS_BIN_ADD : RS_BIN_MUL, fetch(l, rt, accw9, 0), iv);
        put(l, accw9, 0, nv);
        jump(loop);
        mark(done);
        return fetch(l, rt, accw9, 0);
    }
    if (named(name, len, "fold") && args->count == 2) {
        Type rt = expr_type(e);
        Wire accsz9 = num((int64_t)(layout(l, rt).size ? layout(l, rt).size : 8));
        Wire accw9 = call(l, true, runtime_alloc_fn("malloc", 1, true),
                            scalar(RS_TY_PTR), &accsz9, 1);
        Value init = expression(l, args->items[0]);
        put(l, accw9, 0, convert(l, rt, init));
        int fid = find_fn_idx(l->mod, args->items[1]);
        unsigned loop = label(), have = label(), done = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        jump(done);
        mark(have);
        Value item = payload(l, next, some_v);
        if (fid >= 0) {
            const RsFn *cf = &l->mod->fns[fid];
            Wire argv[MAX_CALL_ARGS];
            unsigned n = 0;
            Value av = fetch(l, rt, accw9, 0);
            size_t call_arity = cf->param_count >= cf->closure_cap_count
                                    ? cf->param_count - cf->closure_cap_count : 0;
            size_t item_pstart = 1;
            bool acc_destructured = av.type.kind == RS_TY_TUPLE &&
                av.type.id >= 0 &&
                (size_t)av.type.id < l->mod->tuple_count &&
                cf->param_count > 0 &&
                !(cf->params[0].type == av.type.kind &&
                  cf->params[0].struct_id == av.type.id);
            if (acc_destructured) {
                const RsTupleDef *atd = &l->mod->tuples[av.type.id];
                Layout al = layout(l, av.type);
                item_pstart = atd->count;
                for (size_t ti = 0; ti < atd->count; ti++) {
                    Type tt = tuple_elem_type(atd, ti);
                    Value tv = fetch(l, tt, av.w, (int)al.offsets[ti]);
                    argv[n++] = tv.w;
                    if (pair(tt)) argv[n++] = tv.hi;
                }
            } else {
                argv[n++] = av.w;
                if (pair(av.type)) argv[n++] = av.hi;
            }
            if (call_arity > item_pstart)
                iter_append_item_args(l, item, cf, item_pstart,
                                      call_arity - item_pstart, argv, &n);

            Value nv = call_fn_value(l, fid, rt, argv, n);
            put(l, accw9, 0, nv);
        }
        jump(loop);
        mark(done);
        return fetch(l, rt, accw9, 0);
    }
    if (named(name, len, "try_fold") && args->count == 2) {
        int fid = find_fn_idx(l->mod, args->items[1]);
        if (fid < 0) return default_value(l, expr_type(e));
        const RsFn *cf = &l->mod->fns[fid];
        Type rt = expr_type(e);
        Type atype = cf->param_count > cf->closure_cap_count
                         ? type(cf->params[0].type, cf->params[0].struct_id)
                         : expr_type(args->items[0]);
        Value init0 = expression(l, args->items[0]);
        Value init = init0;
        if (atype.kind == RS_TY_PTR && init0.type.kind == RS_TY_STRUCT)
            init = value(atype, init0.w);
        else if (!(atype.kind == init0.type.kind && atype.id == init0.type.id))
            init = convert(l, atype, init0);
        Wire accsz9 = num((int64_t)(layout(l, atype).size
                                    ? layout(l, atype).size : 8));
        Wire accw9 = call(l, true, runtime_alloc_fn("malloc", 1, true),
                          scalar(RS_TY_PTR), &accsz9, 1);
        put(l, accw9, 0, init);
        const RsEnumDef *red9 =
            (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
             (size_t)rt.id < l->mod->enum_count) ? &l->mod->enums[rt.id] : NULL;
        bool opt9 = red9 && red9->name_len >= 6 &&
                    memcmp(red9->name, "Option", 6) == 0;
        int goodv = red9 ? rs_find_enum_variant(red9, opt9 ? "Some" : "Ok",
                                                opt9 ? 4 : 2) : -1;
        int stopv = red9 ? rs_find_enum_variant(red9, opt9 ? "None" : "Err",
                                                opt9 ? 4 : 3) : -1;
        Binding res = temporary(l, rt);
        set(l, res, default_value(l, rt));
        unsigned loop = label(), have = label(), exhausted = label(),
                 stopped = label(), done = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        jump(exhausted);
        mark(have);
        Value item = payload(l, next, some_v);
        Value accv = fetch(l, atype, accw9, 0);
        Wire argv[MAX_CALL_ARGS];
        unsigned n = 0;
        size_t call_arity = cf->param_count >= cf->closure_cap_count
                                ? cf->param_count - cf->closure_cap_count : 0;
        size_t item_pstart = 1;
        bool acc_destructured = accv.type.kind == RS_TY_TUPLE &&
            accv.type.id >= 0 &&
            (size_t)accv.type.id < l->mod->tuple_count &&
            cf->param_count > 0 &&
            !(cf->params[0].type == accv.type.kind &&
              cf->params[0].struct_id == accv.type.id);
        if (acc_destructured) {
            const RsTupleDef *atd = &l->mod->tuples[accv.type.id];
            Layout al = layout(l, accv.type);
            item_pstart = atd->count;
            for (size_t ti = 0; ti < atd->count; ti++) {
                Type tt = tuple_elem_type(atd, ti);
                Value tv = fetch(l, tt, accv.w, (int)al.offsets[ti]);
                argv[n++] = tv.w;
                if (pair(tt)) argv[n++] = tv.hi;
            }
        } else {
            argv[n++] = accv.w;
            if (pair(accv.type)) argv[n++] = accv.hi;
        }
        if (call_arity > item_pstart)
            iter_append_item_args(l, item, cf, item_pstart,
                                  call_arity - item_pstart, argv, &n);
        Value rv = call_fn_value(l, fid, rt, argv, n);
        if (red9 && goodv >= 0 && stopv >= 0) {
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, rv), num(stopv)), stopped);
            Value pv = payload(l, rv, goodv);
            if (!(pv.type.kind == atype.kind && pv.type.id == atype.id)) {
                if (atype.kind == RS_TY_PTR && pv.type.kind == RS_TY_STRUCT)
                    pv = value(atype, pv.w);
                else
                    pv = convert(l, atype, pv);
            }
            put(l, accw9, 0, pv);
            jump(loop);
            mark(stopped);
            set(l, res, rv);
            jump(done);
            mark(exhausted);
            Value accv2 = fetch(l, atype, accw9, 0);
            Wire ok = frame(l, rt);
            tag_store(l, ok, rt, num(goodv));
            Type pvt = variant_type(&red9->variants[goodv]);
            Value pv2 = accv2;
            if (!(pv2.type.kind == pvt.kind && pv2.type.id == pvt.id)) {
                if (pvt.kind == RS_TY_PTR && pv2.type.kind == RS_TY_STRUCT)
                    pv2 = value(pvt, pv2.w);
                else
                    pv2 = convert(l, pvt, pv2);
            }
            put(l, ok, layout(l, rt).offsets[0], pv2);
            set(l, res, value(rt, ok));
            jump(done);
        } else {
            set(l, res, rv);
            jump(done);
            mark(exhausted);
            jump(done);
        }
        mark(done);
        return get(l, res);
    }
    if (named(name, len, "reduce") && args->count == 1) {
        Type rt = expr_type(e);
        Type it = type(rdef->item_type, rdef->item_sid);
        int fid = find_fn_idx(l->mod, args->items[0]);
        Binding res = temporary(l, rt);
        Binding acc = temporary(l, it);
        Binding seen = temporary(l, scalar(RS_TY_BOOL));
        set(l, seen, value(scalar(RS_TY_BOOL), num(0)));
        unsigned loop = label(), have = label(), done = label(), empty = label(), end = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        jump(done);
        mark(have);
        Value item = payload(l, next, some_v);
        unsigned second = label();
        branch(OP_BRNZ, get(l, seen).w, second);
        set(l, acc, item);
        set(l, seen, value(scalar(RS_TY_BOOL), num(1)));
        jump(loop);
        mark(second);
        if (fid >= 0) {
            Value av = get(l, acc);
            Wire argv[4];
            unsigned n = 0;
            argv[n++] = av.w;
            if (pair(it)) argv[n++] = av.hi;
            argv[n++] = item.w;
            if (pair(it)) argv[n++] = item.hi;
            Value nv = call_fn_value(l, fid, it, argv, n);
            set(l, acc, nv);
        }
        jump(loop);
        mark(done);
        branch(OP_BRZ, get(l, seen).w, empty);
        set(l, res, iter_option(l, rdef->option_enum, true, get(l, acc)));
        jump(end);
        mark(empty);
        set(l, res, iter_option(l, rdef->option_enum, false, unit()));
        mark(end);
        return get(l, res);
    }
    if ((named(name, len, "min") || named(name, len, "max")) && !args->count) {
        bool is_max = named(name, len, "max");
        Type rt = expr_type(e);
        Binding result = temporary(l, type(RS_TY_ENUM, rdef->option_enum));
        set(l, result, iter_option(l, rdef->option_enum, false, unit()));
        unsigned loop = label(), have = label(), better = label(), done = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        jump(done);
        mark(have);
        Value item = payload(l, next, some_v);
        Value cur = get(l, result);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, cur), num(some_v)), better);
        set(l, result, iter_option(l, rdef->option_enum, true, item));
        jump(loop);
        mark(better);
        Value best = payload(l, cur, some_v);
        Wire better_w = binary(l, is_max ? RS_BIN_GT : RS_BIN_LT, item, best).w;
        unsigned skip = label();
        branch(OP_BRZ, better_w, skip);
        set(l, result, iter_option(l, rdef->option_enum, true, item));
        mark(skip);
        jump(loop);
        mark(done);
        Value out = get(l, result);
        if (rt.kind == RS_TY_ENUM && rt.id >= 0 && rt.id != rdef->option_enum)
            out = iter_convert_option(l, out, rt.id);
        return out;
    }
    if (named(name, len, "last") && !args->count) {
        Type rt = expr_type(e);
        Binding result = temporary(l, type(RS_TY_ENUM, rdef->option_enum));
        set(l, result, iter_option(l, rdef->option_enum, false, unit()));
        unsigned loop = label(), have = label(), done = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        jump(done);
        mark(have);
        Value item = payload(l, next, some_v);
        set(l, result, iter_option(l, rdef->option_enum, true, item));
        jump(loop);
        mark(done);
        Value out = get(l, result);
        if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            rt.id != rdef->option_enum)
            out = iter_convert_option(l, out, rt.id);
        return out;
    }
    if (named(name, len, "next") && !args->count)
        return iter_next_option(l, recv_def_id, recv.w);
    if (named(name, len, "nth") && args->count == 1) {
        Wire idx = convert(l, scalar(RS_TY_USIZE), expression(l, args->items[0])).w;
        Binding n = temporary(l, scalar(RS_TY_USIZE));
        set(l, n, value(scalar(RS_TY_USIZE), idx));
        Binding result = temporary(l, type(RS_TY_ENUM, rdef->option_enum));
        unsigned loop = label(), have = label(), found = label(), done = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        set(l, result, iter_option(l, rdef->option_enum, false, unit()));
        jump(done);
        mark(have);
        branch(OP_BRNZ, cmp(CC_EQ, get(l, n).w, num(0)), found);
        set(l, n, value(scalar(RS_TY_USIZE), op2(OP_SUB, get(l, n).w, num(1))));
        jump(loop);
        mark(found);
        set(l, result, iter_convert_option(l, next, rdef->option_enum));
        jump(done);
        mark(done);
        return get(l, result);
    }
    if (named(name, len, "next_back") && !args->count)
        return iter_next_back_option(l, recv_def_id, recv.w);
    if (named(name, len, "for_each") && args->count == 1) {
        int fid = find_fn_idx(l->mod, args->items[0]);
        if (fid >= 0) {
            const RsFn *cf = &l->mod->fns[fid];
            size_t call_arity = cf->param_count >= cf->closure_cap_count
                                    ? cf->param_count - cf->closure_cap_count : 0;
            unsigned loop = label(), have = label(), done = label();
            mark(loop);
            Value next = iter_next_option(l, recv_def_id, recv.w);
            const RsEnumDef *ed = &l->mod->enums[next.type.id];
            int some_v = rs_find_enum_variant(ed, "Some", 4);
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
            jump(done);
            mark(have);
            Value item = payload(l, next, some_v);
            Wire argv[MAX_CALL_ARGS];
            unsigned n = 0;
            if (call_arity > 0)
                iter_append_item_args(l, item, cf, 0, call_arity, argv, &n);

            (void)call_fn_value(l, fid, scalar(RS_TY_VOID), argv, n);
            jump(loop);
            mark(done);
            return unit();
        }
    }
    if (named(name, len, "find_map") && args->count == 1) {
        int fid = find_fn_idx(l->mod, args->items[0]);
        const RsFn *fn = fid >= 0 ? &l->mod->fns[fid] : NULL;
        Type rt = expr_type(e);
        const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                                (size_t)rt.id < l->mod->enum_count)
                                   ? &l->mod->enums[rt.id] : NULL;
        if (fn && red) {
            int sv = rs_find_enum_variant(red, "Some", 4);
            int nv = rs_find_enum_variant(red, "None", 4);
            if (sv >= 0 && nv >= 0) {
                Binding result = temporary(l, rt);
                set(l, result, iter_option(l, rt.id, false, unit()));
                unsigned loop = label(), have = label(), found = label(), done = label();
                mark(loop);
                Value next = iter_next_option(l, recv_def_id, recv.w);
                const RsEnumDef *ed = &l->mod->enums[next.type.id];
                int some_v = rs_find_enum_variant(ed, "Some", 4);
                branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
                jump(done);
                mark(have);
                Value item = payload(l, next, some_v);
                Wire argv[MAX_CALL_ARGS];
                unsigned n = 0;
                size_t call_arity = fn->param_count >= fn->closure_cap_count
                                        ? fn->param_count - fn->closure_cap_count : 0;
                iter_append_item_args(l, item, fn, 0, call_arity, argv, &n);
                Value mapped = call_fn_value(l, fid, rt, argv, n);
                const RsEnumDef *med = &l->mod->enums[mapped.type.id];
                int msome = rs_find_enum_variant(med, "Some", 4);
                branch(OP_BRNZ, cmp(CC_EQ, tag(l, mapped), num(msome)), found);
                jump(loop);
                mark(found);
                Value mp = payload(l, mapped, msome);
                set(l, result, iter_option(l, rt.id, true, mp));
                mark(done);
                return get(l, result);
            }
        }
        return default_value(l, rt);
    }
    if (named(name, len, "min_by_key") && args->count == 1) {
        int fid = find_fn_idx(l->mod, args->items[0]);
        const RsFn *fn = fid >= 0 ? &l->mod->fns[fid] : NULL;
        Type rt = expr_type(e);
        Type it = type(rdef->item_type, rdef->item_sid);
        Type kt = (fn && !rs_type_is_unresolved(fn->ret_type))
                      ? fn_ret_type(fn) : scalar(RS_TY_I64);
        Binding result = temporary(l, rt);
        set(l, result, iter_option(l, rdef->option_enum, false, unit()));
        Binding best = temporary(l, it);
        Binding bestk = temporary(l, kt);
        Binding seen = temporary(l, scalar(RS_TY_BOOL));
        set(l, seen, value(scalar(RS_TY_BOOL), num(0)));
        unsigned loop = label(), have = label(), first = label(), keep = label(), done = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        jump(done);
        mark(have);
        Value item = payload(l, next, some_v);
        Value key = kt.kind == RS_TY_INFER ? convert(l, kt, item) : item;
        if (fn) {
            Wire argv[MAX_CALL_ARGS];
            unsigned n = 0;
            size_t call_arity = fn->param_count >= fn->closure_cap_count
                                    ? fn->param_count - fn->closure_cap_count : 0;
            iter_append_item_args(l, item, fn, 0, call_arity, argv, &n);
            key = call_fn_value(l, fid, kt, argv, n);
        } else {
            key = convert(l, kt, item);
        }
        branch(OP_BRZ, get(l, seen).w, first);
        {
            Wire better = binary(l, RS_BIN_LT, key, get(l, bestk)).w;
            branch(OP_BRNZ, better, keep);
        }
        jump(loop);
        mark(keep);
        set(l, best, item);
        set(l, bestk, key);
        jump(loop);
        mark(first);
        set(l, seen, value(scalar(RS_TY_BOOL), num(1)));
        set(l, best, item);
        set(l, bestk, key);
        jump(loop);
        mark(done);
        {
            unsigned empty = label(), finish = label();
            branch(OP_BRZ, get(l, seen).w, empty);
            set(l, result, iter_option(l, rdef->option_enum, true, get(l, best)));
            jump(finish);
            mark(empty);
            set(l, result, iter_option(l, rdef->option_enum, false, unit()));
            mark(finish);
        }
        return get(l, result);
    }
    if (named(name, len, "max_by_key") && args->count == 1) {
        int fid = find_fn_idx(l->mod, args->items[0]);
        const RsFn *fn = fid >= 0 ? &l->mod->fns[fid] : NULL;
        Type rt = expr_type(e);
        Type it = type(rdef->item_type, rdef->item_sid);
        Type kt = (fn && !rs_type_is_unresolved(fn->ret_type))
                      ? fn_ret_type(fn) : scalar(RS_TY_I64);
        Binding result = temporary(l, rt);
        set(l, result, iter_option(l, rdef->option_enum, false, unit()));
        Binding best = temporary(l, it);
        Binding bestk = temporary(l, kt);
        Binding seen = temporary(l, scalar(RS_TY_BOOL));
        set(l, seen, value(scalar(RS_TY_BOOL), num(0)));
        unsigned loop = label(), have = label(), first = label(), keep = label(), done = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        jump(done);
        mark(have);
        Value item = payload(l, next, some_v);
        Value key = item;
        if (fn) {
            Wire argv[MAX_CALL_ARGS];
            unsigned n = 0;
            size_t call_arity = fn->param_count >= fn->closure_cap_count
                                    ? fn->param_count - fn->closure_cap_count : 0;
            iter_append_item_args(l, item, fn, 0, call_arity, argv, &n);
            key = call_fn_value(l, fid, kt, argv, n);
        } else {
            key = convert(l, kt, item);
        }
        branch(OP_BRZ, get(l, seen).w, first);
        {
            Wire better = binary(l, RS_BIN_GT, key, get(l, bestk)).w;
            branch(OP_BRNZ, better, keep);
        }
        jump(loop);
        mark(keep);
        set(l, best, item);
        set(l, bestk, key);
        jump(loop);
        mark(first);
        set(l, seen, value(scalar(RS_TY_BOOL), num(1)));
        set(l, best, item);
        set(l, bestk, key);
        jump(loop);
        mark(done);
        {
            unsigned empty = label(), finish = label();
            branch(OP_BRZ, get(l, seen).w, empty);
            set(l, result, iter_option(l, rdef->option_enum, true, get(l, best)));
            jump(finish);
            mark(empty);
            set(l, result, iter_option(l, rdef->option_enum, false, unit()));
            mark(finish);
        }
        return get(l, result);
    }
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
        return get(l, fresult);
    }
    if ((named(name, len, "any") || named(name, len, "all")) &&
        args->count == 1) {
        bool is_any = named(name, len, "any");
        int fid = find_fn_idx(l->mod, args->items[0]);
        Binding result = temporary(l, scalar(RS_TY_BOOL));
        set(l, result, value(scalar(RS_TY_BOOL), num(is_any ? 0 : 1)));
        if (fid >= 0) {
            const RsFn *cf = &l->mod->fns[fid];
            size_t call_arity = cf->param_count >= cf->closure_cap_count
                                    ? cf->param_count - cf->closure_cap_count : 0;
            unsigned loop = label(), have = label(), done = label();
            mark(loop);
            Value next = iter_next_option(l, recv_def_id, recv.w);
            const RsEnumDef *ed = &l->mod->enums[next.type.id];
            int some_v = rs_find_enum_variant(ed, "Some", 4);
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
            jump(done);
            mark(have);
            Value item = payload(l, next, some_v);
            Wire argv[MAX_CALL_ARGS];
            unsigned n = 0;
            if (call_arity > 0)
                iter_append_item_args(l, item, cf, 0, call_arity, argv, &n);
            Value pred = call_fn_value(l, fid, scalar(RS_TY_BOOL), argv, n);
            pred = convert(l, scalar(RS_TY_BOOL), pred);
            if (is_any) {
                set(l, result, value(scalar(RS_TY_BOOL), num(1)));
                branch(OP_BRNZ, pred.w, done);
                set(l, result, value(scalar(RS_TY_BOOL), num(0)));
            } else {
                branch(OP_BRNZ, pred.w, loop);
                set(l, result, value(scalar(RS_TY_BOOL), num(0)));
                jump(done);
            }
            jump(loop);
            mark(done);
        }
        return get(l, result);
    }
    if ((named(name, len, "position") || named(name, len, "rposition")) &&
        args->count == 1) {
        bool is_rpos = named(name, len, "rposition");
        int fid = find_fn_idx(l->mod, args->items[0]);
        Type rt = expr_type(e);
        const RsEnumDef *oed = &l->mod->enums[rt.id];
        int none_v = rs_find_enum_variant(oed, "None", 4);
        int some_v = rs_find_enum_variant(oed, "Some", 4);
        Binding result = temporary(l, rt);
        Value nonev = value(rt, frame(l, rt));
        store(scalar(RS_TY_I32), nonev.w, 0, num(none_v));
        set(l, result, nonev);
        if (fid >= 0) {
            const RsFn *cf = &l->mod->fns[fid];
            size_t call_arity = cf->param_count >= cf->closure_cap_count
                                    ? cf->param_count - cf->closure_cap_count : 0;
            Binding idx = temporary(l, scalar(RS_TY_USIZE));
            set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
            unsigned loop = label(), have = label(), found = label(), done = label();
            mark(loop);
            Value next = iter_next_option(l, recv_def_id, recv.w);
            const RsEnumDef *ed = &l->mod->enums[next.type.id];
            int nsome = rs_find_enum_variant(ed, "Some", 4);
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(nsome)), have);
            jump(done);
            mark(have);
            Value item = payload(l, next, nsome);
            Wire argv[MAX_CALL_ARGS];
            unsigned n = 0;
            if (call_arity > 0)
                iter_append_item_args(l, item, cf, 0, call_arity, argv, &n);
            Value pred = call_fn_value(l, fid, scalar(RS_TY_BOOL), argv, n);
            pred = convert(l, scalar(RS_TY_BOOL), pred);
            branch(OP_BRNZ, pred.w, found);
            set(l, idx, value(scalar(RS_TY_USIZE),
                              op2(OP_ADD, get(l, idx).w, num(1))));
            jump(loop);
            mark(found);
            {
                Wire ok = frame(l, rt);
                tag_store(l, ok, rt, num(some_v));
                put(l, ok, layout(l, rt).offsets[0], get(l, idx));
                set(l, result, value(rt, ok));
            }
            if (is_rpos) {
                set(l, idx, value(scalar(RS_TY_USIZE),
                                  op2(OP_ADD, get(l, idx).w, num(1))));
                jump(loop);
            }
            mark(done);
        }
        return get(l, result);
    }
    Type rt = type(RS_TY_STRUCT, sid);
    Wire dest = frame(l, rt);
    /* Trap-like default is never reached; every adapter below fills state. */
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0, num((uint64_t)def_id + 1));
    {
        Wire ilen = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, ilen);
    }
    if (def->kind == RS_ITER_ABSTRACT && named(name, len, "zip") && args->count == 1) {
        Value second = expression(l, args->items[0]);
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_SECOND), 0, second.w);
        return value(rt, dest);
    }
    if (def->kind == RS_ITER_ZIP && named(name, len, "zip") && args->count == 1) {
        Value second = expression(l, args->items[0]);
        if (def->base2 >= 0 &&
            (second.type.kind == RS_TY_SLICE ||
             second.type.kind == RS_TY_ARRAY)) {
            Value sv = second;
            if (sv.type.kind == RS_TY_ARRAY) {
                Type st, et;
                Wire vd, vl;
                if (lower_slice_view(l, sv, &st, &vd, &vl, &et))
                    sv = (Value){st, vd, vl};
            }
            second = iter_slice_from_def(l, sv, def->base2);
        }
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_SECOND), 0, second.w);
        Wire l1 = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
        Wire l2 = load(scalar(RS_TY_USIZE), offset(second.w, ITER_OFF_LEN), 0);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0,
              mux(cmp(CC_LT, l1, l2), l1, l2));
        return value(rt, dest);
    }
    if (def->kind == RS_ITER_MAP || def->kind == RS_ITER_FILTER ||
        def->kind == RS_ITER_TAKE_WHILE || def->kind == RS_ITER_SKIP_WHILE ||
        def->kind == RS_ITER_FILTER_MAP) {
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        iter_store_captures(l, def->fn_idx, dest);
        return value(rt, dest);
    }
    if (def->kind == RS_ITER_FLAT_MAP) {
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        iter_store_captures(l, def->fn_idx, dest);
        Type inner_t = type(def->state_type, def->state_sid);
        uint32_t isz = (inner_t.kind == RS_TY_STRUCT && inner_t.id >= 0 &&
                        (size_t)inner_t.id < l->mod->struct_count)
                           ? layout(l, inner_t).size : 0;
        if (!isz) isz = 8;
        Wire sz = num(isz);
        Wire cell = call(l, true, runtime_alloc_fn("malloc", 1, true),
                         scalar(RS_TY_PTR), &sz, 1);
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_SECOND), 0, cell);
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
        if (def->base2 >= 0 &&
            (second.type.kind == RS_TY_SLICE ||
             second.type.kind == RS_TY_ARRAY)) {
            Value sv = second;
            if (sv.type.kind == RS_TY_ARRAY) {
                Type st, et;
                Wire vd, vl;
                if (lower_slice_view(l, sv, &st, &vd, &vl, &et))
                    sv = (Value){st, vd, vl};
            }
            second = iter_slice_from_def(l, sv, def->base2);
        }
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_SECOND), 0, second.w);
        Wire l1 = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
        Wire l2 = load(scalar(RS_TY_USIZE), offset(second.w, ITER_OFF_LEN), 0);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0,
              op2(OP_ADD, l1, l2));
        return value(rt, dest);
    }
    return value(rt, dest);
}

static Value iter_repeat(Lower *l, const RsExpr *e, Type rt) {
    Wire dest = frame(l, rt);
    int did = l->mod->structs[rt.id].iter_def - 1;
    const RsIterDef *def = &l->mod->iters[did];
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0, num((uint64_t)did + 1));
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, num(INT64_MAX));
    Value val = expression(l, e->u.call.args.items[0]);
    Type it = type(def->item_type, def->item_sid);
    iter_store_value(l, dest, ITER_OFF_STATE, it, convert(l, it, val));
    return value(rt, dest);
}

static Value iter_empty(Lower *l, const RsExpr *e) {
    Type rt = type(RS_TY_STRUCT, e->struct_id);
    Wire dest = frame(l, rt);
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    int did = l->mod->structs[e->struct_id].iter_def - 1;
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0, num((uint64_t)did + 1));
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

static Value iter_successors(Lower *l, const RsExpr *e, Type rt) {
    if (rt.kind != RS_TY_STRUCT || rt.id < 0 ||
        (size_t)rt.id >= l->mod->struct_count ||
        l->mod->structs[rt.id].iter_def <= 0) {
        cf_micro_diag_error_at(e->span.line, e->span.col,
                               "invalid successors iterator type");
        return default_value(l, rt);
    }
    int did = l->mod->structs[rt.id].iter_def - 1;
    const RsIterDef *def = &l->mod->iters[did];
    Wire dest = frame(l, rt);
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
          num((uint64_t)did + 1));
    store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, num(0));
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, num(0));
    Type it = type(def->item_type, def->item_sid);
    Value first = expression(l, e->u.call.args.items[0]);
    iter_store_value(l, dest, ITER_OFF_STATE, it, convert(l, it, first));
    iter_store_captures(l, def->fn_idx, dest);
    return value(rt, dest);
}

static Value iter_from_fn(Lower *l, const RsExpr *e, Type rt) {
    if (rt.kind != RS_TY_STRUCT || rt.id < 0 ||
        (size_t)rt.id >= l->mod->struct_count ||
        l->mod->structs[rt.id].iter_def <= 0) {
        cf_micro_diag_error_at(e->span.line, e->span.col,
                               "invalid from_fn iterator type");
        return default_value(l, rt);
    }
    int did = l->mod->structs[rt.id].iter_def - 1;
    const RsIterDef *def = &l->mod->iters[did];
    Wire dest = frame(l, rt);
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
          num((uint64_t)did + 1));
    store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, num(0));
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, num(0));
    iter_store_captures(l, def->fn_idx, dest);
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

static Value iter_chars(Lower *l, const RsExpr *e, Value recv) {
    Type rt = type(RS_TY_STRUCT, e->struct_id);
    Wire dest = frame(l, rt);
    int did = l->mod->structs[e->struct_id].iter_def - 1;
    Wire data, len;
    str_ptr_len(l, e->u.method_call.receiver, recv, &data, &len);
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0, num((uint64_t)did + 1));
    store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, data);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, len);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    return value(rt, dest);
}

static Value iter_range(Lower *l, const RsExpr *e) {
    Type rt = type(RS_TY_STRUCT, e->struct_id);
    const RsIterDef *def = &l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1];
    Type it = type(def->item_type, def->item_sid);
    Wire dest = frame(l, rt);
    /* Zero the whole frame: unused slots (e.g. PTR for ranges)
     * must not leak garbage into equality/clone copies. */
    copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
    int did = l->mod->structs[e->struct_id].iter_def - 1;
    Wire flags = num(e->u.range_expr.inclusive ? ITER_FLAG_INCL : 0);
    if (!e->u.range_expr.hi) flags = op2(OP_OR, flags, num(ITER_FLAG_OPEN));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, flags);
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0, num((uint64_t)did + 1));
    Value lo = e->u.range_expr.lo ? expression(l, e->u.range_expr.lo) : value(it, num(0));
    Value hi = e->u.range_expr.hi ? expression(l, e->u.range_expr.hi)
                           : value(it, num(uns(it) ? -1 : INT64_MAX));
    if ((rs_type_is_unresolved(it.kind) ||
         ((it.kind == RS_TY_STRUCT || it.kind == RS_TY_ENUM ||
           it.kind == RS_TY_PTR || it.kind == RS_TY_SLICE ||
           it.kind == RS_TY_TUPLE) && it.id < 0)) &&
        !rs_type_is_unresolved(lo.type.kind) && lo.type.id >= 0)
        it = lo.type;
    lo = convert(l, it, lo);
    hi = convert(l, it, hi);
    iter_store_value(l, dest, ITER_OFF_STATE, it, lo);
    iter_store_value(l, dest, ITER_OFF_SECOND, it, hi);
    iter_store_value(l, dest, ITER_OFF_POS, it, lo);
        if (!e->u.range_expr.hi) {
            /* Open-ended range: length is unbounded for len()/take(). */
            store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, num(INT64_MAX));
        } else 
        if (it.kind >= RS_TY_BOOL && it.kind <= RS_TY_F64) {
        Binding n = temporary(l, scalar(RS_TY_USIZE));
        unsigned empty = label(), done = label();
        branch(OP_BRNZ, cmp(CC_LT, hi.w, lo.w), empty);
        Wire diff = op2(OP_SUB, hi.w, lo.w);
        if (e->u.range_expr.inclusive)
            diff = op2(OP_ADD, diff, num(1));
        set(l, n, value(scalar(RS_TY_USIZE), diff));
        jump(done);
        mark(empty);
        set(l, n, value(scalar(RS_TY_USIZE), num(0)));
        mark(done);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, get(l, n).w);
    } else {
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, num(0));
    }
    return value(rt, dest);
}

static bool lower_container_name_starts(const char *name, size_t len,
                                        const char *prefix) {
    return lower_name_base_is(name, len, prefix);
}

static Value array_collect_value(Lower *l, Value arr, Type vt) {
    Type et = type(arr.type.elem, arr.type.elem_id);
    Type vet;
    if (lower_vec_info(l, vt, &vet)) {
        size_t count = arr.type.len;
        Wire dest = frame(l, vt);
        vec_init_field(l, dest, et, num((int64_t)count));
        for (size_t i = 0; i < count; i++) {
            Wire src = indexed(l, arr.w, et, num((int64_t)i));
            Value iv = fetch(l, et, src, 0);
            vec_push_field(l, dest, et, convert(l, et, iv));
        }
        return value(vt, dest);
    }
    unsigned esz = layout(l, et).size;
    if (!esz) esz = 1;
    size_t count = arr.type.len;
    Wire bytes = op2(OP_MUL, num(count), num(esz));
    Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                    scalar(RS_TY_PTR), &bytes, 1);
    for (size_t i = 0; i < count; i++) {
        Wire src = indexed(l, arr.w, et, num((int64_t)i));
        Wire dst = indexed(l, mem, et, num((int64_t)i));
        put(l, dst, 0, convert(l, et, fetch(l, et, src, 0)));
    }
    Wire dest = frame(l, vt);
    store(scalar(RS_TY_PTR), dest, 0, mem);
    return value(vt, dest);
}

static Value iter_collect_value(Lower *l, Value recv, Type vt) {
    if (recv.type.kind != RS_TY_STRUCT || recv.type.id < 0 ||
        (size_t)recv.type.id >= l->mod->struct_count)
        return default_value(l, vt);
    const RsStructDef *sd = &l->mod->structs[recv.type.id];
    if (sd->iter_def <= 0) return default_value(l, vt);
    int recv_def_id = sd->iter_def - 1;
    const RsIterDef *rdef = &l->mod->iters[recv_def_id];
    Type et = type(rdef->item_type, rdef->item_sid);
    Wire count = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
    Type vet;
    if (lower_vec_info(l, vt, &vet)) {
        Wire dest = frame(l, vt);
        et = vet;
        vec_init_field(l, dest, et, count);
        unsigned loop = label(), have = label(), done = label();
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        jump(done);
        mark(have);
        {
            (void)payload(l, next, some_v);
            Wire ep = offset(next.w, layout(l, next.type).offsets[0]);
            Wire pargs[3] = { dest, num((int64_t)(layout(l, et).size ? layout(l, et).size : 1)), ep };
            (void)vec_cfrt_call(l, "cf_vec_push", scalar(RS_TY_VOID), pargs, 3);
        }
        jump(loop);
        mark(done);
        return value(vt, dest);
    }
    unsigned esz = layout(l, et).size;
    if (!esz) esz = 1;
    Wire bytes = op2(OP_MUL, count, num(esz));
    Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                    scalar(RS_TY_PTR), &bytes, 1);
    Binding idx = temporary(l, scalar(RS_TY_USIZE));
    set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
    unsigned loop = label(), have = label(), done = label();
    mark(loop);
    Value next = iter_next_option(l, recv_def_id, recv.w);
    const RsEnumDef *ed = &l->mod->enums[next.type.id];
    int some_v = rs_find_enum_variant(ed, "Some", 4);
    branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
    jump(done);
    mark(have);
    Value item = payload(l, next, some_v);
    Wire addr = indexed(l, mem, et, get(l, idx).w);
    put(l, addr, 0, convert(l, et, item));
    set(l, idx, value(scalar(RS_TY_USIZE),
                      op2(OP_ADD, get(l, idx).w, num(1))));
    jump(loop);
    mark(done);
    Wire dest = frame(l, vt);
    store(scalar(RS_TY_PTR), dest, 0, mem);
    return value(vt, dest);
}

/* Find the `Type::from` function used by `?` when the source and destination
 * error payloads differ (From<E> conversions). */
static const RsFn *lower_find_from_fn(Lower *l, Type t, Type src) {
    if ((t.kind != RS_TY_STRUCT && t.kind != RS_TY_ENUM) || t.id < 0)
        return NULL;
    const char *tn = NULL;
    size_t tl = 0;
    if (t.kind == RS_TY_STRUCT && (size_t)t.id < l->mod->struct_count) {
        tn = l->mod->structs[t.id].name;
        tl = l->mod->structs[t.id].name_len;
    } else if (t.kind == RS_TY_ENUM && (size_t)t.id < l->mod->enum_count) {
        tn = l->mod->enums[t.id].name;
        tl = l->mod->enums[t.id].name_len;
    }
    if (!tn || tl == 0) return NULL;
    for (size_t i = 0; i < l->mod->fn_count; i++) {
        const RsFn *fn = &l->mod->fns[i];
        if (fn->param_count != 1) continue;
        if (!lower_fn_is_type_method(fn->name, fn->name_len, tn, tl,
                                     "from", 4))
            continue;
        Type pt = param_type(&fn->params[0]);
        if (pt.kind == src.kind && pt.id == src.id) return fn;
        /* Duplicate definitions of the same nominal type can be interned
         * under different ids; compare their names as a fallback. */
        if (pt.kind == src.kind &&
            (pt.kind == RS_TY_STRUCT || pt.kind == RS_TY_ENUM)) {
            const char *pn = NULL, *sn = NULL;
            if (pt.kind == RS_TY_STRUCT && pt.id >= 0 &&
                (size_t)pt.id < l->mod->struct_count &&
                src.id >= 0 && (size_t)src.id < l->mod->struct_count) {
                pn = l->mod->structs[pt.id].name;
                sn = l->mod->structs[src.id].name;
            } else if (pt.kind == RS_TY_ENUM && pt.id >= 0 &&
                       (size_t)pt.id < l->mod->enum_count &&
                       src.id >= 0 && (size_t)src.id < l->mod->enum_count) {
                pn = l->mod->enums[pt.id].name;
                sn = l->mod->enums[src.id].name;
            }
            if (pn && sn && strcmp(pn, sn) == 0) return fn;
        }
        if (pt.kind == RS_TY_PTR && pt.id >= 0 &&
            (size_t)pt.id < l->mod->ptr_count &&
            l->mod->ptrs[pt.id].elem_type == src.kind &&
            l->mod->ptrs[pt.id].elem_struct_id == src.id)
            return fn;
    }
    return NULL;
}

static const char *lower_aggregate_name(const RsModule *mod, RsTypeKind k, int id) {
    if (k == RS_TY_STRUCT && id >= 0 && (size_t)id < mod->struct_count)
        return mod->structs[id].name;
    if (k == RS_TY_ENUM && id >= 0 && (size_t)id < mod->enum_count)
        return mod->enums[id].name;
    return NULL;
}

static Value convert_from_fn(Lower *l, Type t, Value v) {
    const RsFn *fn = lower_find_from_fn(l, t, v.type);
    if (fn) {
        Wire argv[2];
        unsigned n = 0;
        argv[n++] = v.w;
        if (pair(v.type)) argv[n++] = v.hi;
        return call_fn_value(l, (int)(fn - l->mod->fns), t, argv, n);
    }
    /* No From impl: build the matching variant of the destination enum when
     * one of its payload types is the source type (possibly interned twice
     * under different ids). */
    if (t.kind == RS_TY_ENUM && t.id >= 0 && (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[t.id];
        const char *sn = lower_aggregate_name(l->mod, v.type.kind, v.type.id);
        int chosen = -1;
        for (size_t vi = 0; vi < ed->variant_count; vi++) {
            const RsEnumVariant *ev = &ed->variants[vi];
            if (!ev->has_payload) continue;
            Type pt = variant_type(ev);
            if (pt.kind == v.type.kind && pt.id == v.type.id) { chosen = (int)vi; break; }
            if (chosen < 0 && sn) {
                const char *pn = lower_aggregate_name(l->mod, pt.kind, pt.id);
                if (pn && strcmp(pn, sn) == 0) chosen = (int)vi;
            }
        }
        if (chosen >= 0) {
            const RsEnumVariant *ev = &ed->variants[chosen];
            Type pt = variant_type(ev);
            Wire dest = frame(l, t);
            tag_store(l, dest, t, num(chosen));
            Value pv;
            if (pt.kind == v.type.kind && pt.id == v.type.id) pv = v;
            else if (pt.kind == v.type.kind && pt.id != v.type.id &&
                     lower_aggregate_name(l->mod, pt.kind, pt.id) &&
                     lower_aggregate_name(l->mod, v.type.kind, v.type.id) &&
                     strcmp(lower_aggregate_name(l->mod, pt.kind, pt.id),
                            lower_aggregate_name(l->mod, v.type.kind, v.type.id)) == 0)
                pv = v; /* same nominal type, duplicate id: identical layout */
            else
                pv = convert(l, pt, v);
            put(l, dest, layout(l, t).offsets[0], pv);
            return value(t, dest);
        }
    }
    return (Value){t, WIRE_NONE, WIRE_NONE};
}

/* Decimal String for an integer scalar.  String holds only the data
 * pointer, so digits are written backwards into a heap buffer and the
 * result starts at the first byte written. */
static Value string_from_int(Lower *l, Type rt, Value v) {
    Type u8t = scalar(RS_TY_U8);
    bool is_unsigned = uns(v.type);
    Wire size = num(32);
    Wire buf = call(l, true, runtime_alloc_fn("malloc", 1, true),
                    scalar(RS_TY_PTR), &size, 1);
    Wire neg = num(0);
    Wire mag;
    if (is_unsigned) {
        mag = convert(l, scalar(RS_TY_U64), v).w;
    } else {
        Value iv = convert(l, scalar(RS_TY_I64), v);
        neg = cmp(CC_LT, iv.w, num(0));
        mag = mux(neg, op2(OP_SUB, num(0), iv.w), iv.w);
    }
    Binding end = temporary(l, scalar(RS_TY_USIZE));
    set(l, end, value(scalar(RS_TY_USIZE), num(31)));
    Binding val = temporary(l, scalar(RS_TY_U64));
    set(l, val, value(scalar(RS_TY_U64), mag));
    put(l, indexed(l, buf, u8t, num(31)), 0, value(u8t, num(0)));
    unsigned loop = label();
    mark(loop);
    Wire cur = get(l, val).w;
    Wire q = op2(OP_UDIV, cur, num(10));
    Wire rem = op2(OP_UMOD, cur, num(10));
    set(l, val, value(scalar(RS_TY_U64), q));
    set(l, end, value(scalar(RS_TY_USIZE),
                       op2(OP_SUB, get(l, end).w, num(1))));
    put(l, indexed(l, buf, u8t, get(l, end).w), 0,
        value(u8t, op2(OP_ADD, rem, num(48))));
    branch(OP_BRNZ, q, loop);
    unsigned nosign = label();
    branch(OP_BRZ, neg, nosign);
    set(l, end, value(scalar(RS_TY_USIZE),
                       op2(OP_SUB, get(l, end).w, num(1))));
    put(l, indexed(l, buf, u8t, get(l, end).w), 0, value(u8t, num(45)));
    mark(nosign);
    Wire start = op2(OP_ADD, buf, get(l, end).w);
    Wire dest = frame(l, rt);
    store(scalar(RS_TY_PTR), dest, 0, start);
    store(scalar(RS_TY_USIZE), dest, 8, op2(OP_SUB, num(31), get(l, end).w));
    return value(rt, dest);
}

/* Replay a staged thread spawn (deferred execution): if the
 * inner frame is still pending (state 0), run the staged call
 * under a panic guard and record state 1 (ok, result at +16)
 * or 2 (panicked). Used by join() and by recv() on an empty
 * channel (a staged producer must run before recv can fail). */
static void emit_thread_replay(Lower *l, Value a, Type pt) {
    Wire inner0 = load(scalar(RS_TY_PTR), a.w, 0);
    Wire st0 = load(scalar(RS_TY_I32), inner0, 0);
    unsigned rdone = label();
    branch(OP_BRNZ, cmp(CC_NE, st0, num(0)), rdone);
    {
            unsigned panicked = label(), gdone = label();
            bool guard = !(g_cf.cli_flags & CLI_VERILOG);
            Wire jb = WIRE_NONE;
            if (guard) {
                jb = stack_bytes(l, 512, 8);
                Type parms[1] = { scalar(RS_TY_PTR) };
                int sjid = runtime_cfrt_fn(l, "_setjmp",
                                           scalar(RS_TY_I32), parms, 1);
                Wire sargs[1] = { jb };
                Wire sr = call(l, true, sjid, scalar(RS_TY_I32), sargs, 1);
                branch(OP_BRNZ, sr, panicked);
                int rgid = runtime_cfrt_fn(l, "cf_panic_register",
                                           scalar(RS_TY_VOID), parms, 1);
                call(l, true, rgid, scalar(RS_TY_VOID), sargs, 1);
            }
            /* Load staging state only after the guard calls:
             * wires loaded before setjmp may not survive it. */
            Wire inner = load(scalar(RS_TY_PTR), a.w, 0);
            /* Mark running (3) before dispatch: a recv() inside the
             * replayed thread must not replay this thread again. */
            store(scalar(RS_TY_I32), inner, 0, num(3));
            Wire stage = load(scalar(RS_TY_PTR), inner, 8);
            g_cf.nodes[stage].aux |= MEM_AUX_VOLATILE;
            Wire fidw = load(scalar(RS_TY_I64), stage, 0);
            g_cf.nodes[fidw].aux |= MEM_AUX_VOLATILE;
            Wire dest2 = WIRE_NONE;
            if (indirect_result(l, pt)) dest2 = frame(l, pt);
            /* Dispatch over candidate callees (closures and
             * nullary fns) matching the staged fn index. */
            for (size_t ci9 = 0; ci9 < l->mod->fn_count; ci9++) {
                const RsFn *cf9 = &l->mod->fns[ci9];
                if (!rs_module_crate_active(cf9->module_id)) continue;
                if (cf9->extern_name) continue;
                if (cf9->is_test && !l->mod->test_mode) continue;
                bool cand9 =
                    (RS_STR_PREFIX(cf9->name, cf9->name_len, "_rs_closure_")) ||
                    cf9->param_count == 0;
                if (!cand9) continue;
                if (cf9->type_param_count > 0 &&
                    !cf9->mono_instantiated)
                    continue;
                if (skip_closure_template(l->mod, ci9)) continue;
                if (s_rust_part_count <= 1 && l->fn_core[ci9] < 0) continue;
                unsigned nextl = label();
                branch(OP_BRNZ, cmp(CC_NE, fidw, num((int64_t)ci9)),
                       nextl);
                {
                    Wire argv9[MAX_CALL_ARGS];
                    unsigned n9 = 0;
                    if (dest2 != WIRE_NONE) argv9[n9++] = dest2;
                    /* Branch-free replay: word count per param
                     * is compile-time from the candidate's
                     * signature; slot0 holds the scalar word,
                     * record pointer, or pair word0. */
                    for (size_t pi9 = 0; pi9 < cf9->param_count; pi9++) {
                        unsigned eoff9 = 64 + (unsigned)pi9 * 24;
                        Type pt9 = type(cf9->params[pi9].type,
                                        cf9->params[pi9].struct_id);
                        Wire a9 = load(scalar(RS_TY_PTR), stage,
                                       (int)eoff9);
                        g_cf.nodes[a9].aux |= MEM_AUX_VOLATILE;
                        argv9[n9++] = a9;
                        if (pair(pt9) &&
                            (!cf9->params[pi9].is_ref ||
                             pt9.kind == RS_TY_SLICE ||
                             pi9 >= cf9->param_count -
                                        cf9->closure_cap_count)) {
                            Wire b9 = load(scalar(RS_TY_PTR), stage,
                                           (int)eoff9 + 8);
                            g_cf.nodes[b9].aux |= MEM_AUX_VOLATILE;
                            argv9[n9++] = b9;
                        }
                    }
                    Wire w9 = call_resolved(
                        l, (int)ci9,
                        dest2 != WIRE_NONE ? scalar(RS_TY_VOID) : pt,
                        argv9, n9);
                    Value rv9;
                    if (dest2 != WIRE_NONE)
                        rv9 = fetch(l, pt, dest2, 0);
                    else if (pt.kind == RS_TY_VOID)
                        rv9 = unit();
                    else
                        rv9 = value(pt, fp(pt) ? w9 : narrow(pt, w9));
                    put(l, offset(inner, 16), 0, rv9);
                    store(scalar(RS_TY_I32), inner, 0, num(1));
                    jump(gdone);
                }
                mark(nextl);
            }
            jump(gdone);
            if (guard) {
                mark(panicked);
                Wire inner2 = load(scalar(RS_TY_PTR), a.w, 0);
                store(scalar(RS_TY_I32), inner2, 0, num(2));
                jump(rdone);
            }
            mark(gdone);
            if (guard) {
                Type parms[1] = { scalar(RS_TY_PTR) };
                Wire uargs[1] = { jb };
                int uid = runtime_cfrt_fn(l, "cf_panic_unregister",
                                          scalar(RS_TY_VOID), parms, 1);
                call(l, true, uid, scalar(RS_TY_VOID), uargs, 1);
            }
            jump(rdone);
    }
    mark(rdone);
}

static void string_append_bytes(Lower *l, Value a, Wire adata, Wire alen) {
    Wire old = load(scalar(RS_TY_PTR), a.w, 0);
    Wire oldlen = load(scalar(RS_TY_USIZE), a.w, 8);
    Wire total = op2(OP_ADD, op2(OP_ADD, oldlen, alen), num(1));
    Wire np = call(l, true, runtime_alloc_fn("malloc", 1, true),
                   scalar(RS_TY_PTR), &total, 1);
    Wire oargs[3] = { np, old, oldlen };
    (void)call(l, true, runtime_alloc_fn("memcpy", 3, true),
               scalar(RS_TY_PTR), oargs, 3);
    Wire margs[3] = { op2(OP_ADD, np, oldlen), adata, alen };
    (void)call(l, true, runtime_alloc_fn("memcpy", 3, true),
               scalar(RS_TY_PTR), margs, 3);
    store(scalar(RS_TY_U8), op2(OP_ADD, np, total), -1, num(0));
    store(scalar(RS_TY_PTR), a.w, 0, np);
    store(scalar(RS_TY_USIZE), a.w, 8, op2(OP_ADD, oldlen, alen));
}

static void lower_map_normalize_type(Lower *l, Type *tp) {
    if (tp->kind == RS_TY_PTR && tp->id >= 0 &&
        (size_t)tp->id < l->mod->ptr_count &&
        l->mod->ptrs[tp->id].elem_type == RS_TY_SLICE &&
        l->mod->ptrs[tp->id].elem_struct_id >= 0 &&
        (size_t)l->mod->ptrs[tp->id].elem_struct_id < l->mod->slice_count) {
        int sid = l->mod->ptrs[tp->id].elem_struct_id;
        const RsSliceDef *sd = &l->mod->slices[sid];
        *tp = type(RS_TY_SLICE, sid);
        tp->elem = sd->elem_type;
        tp->elem_id = sd->elem_struct_id;
    }
}

/* Vec<u8>/VecDeque<u8> keys compare by contents, like String keys:
 * without this the map key bytes are the Vec handle pointer, so an
 * equal slice/vec lookup never matches the inserted key. */
static bool lower_map_key_is_byte_vec(Lower *l, Type kt) {
    Type et;
    return kt.kind == RS_TY_STRUCT && lower_vec_info(l, kt, &et) &&
           et.kind == RS_TY_U8;
}
static void lower_map_key_view_ex(Lower *l, const RsExpr *ke, Type kt,
                                  Wire *kd, Wire *kl, Value *kv_out) {
    Value kv = expression(l, ke);
    if (kv.type.kind == RS_TY_PTR && kv.type.id >= 0 &&
        (size_t)kv.type.id < l->mod->ptr_count &&
        l->mod->ptrs[kv.type.id].elem_type >= RS_TY_BOOL &&
        l->mod->ptrs[kv.type.id].elem_type <= RS_TY_F64 &&
        kt.kind >= RS_TY_BOOL && kt.kind <= RS_TY_F64) {
        kv = fetch(l, kt, kv.w, 0);
    } else if (kv.type.kind != kt.kind || kv.type.id != kt.id) {
        kv = convert(l, kt, kv);
    }
    Wire stmp = frame(l, kt);
    put(l, stmp, 0, kv);
    *kd = stmp;
    unsigned sz = layout(l, kt).size;
    *kl = num((int64_t)(sz ? sz : 8));
    if (kt.kind == RS_TY_SLICE || lower_map_key_is_byte_vec(l, kt) ||
        (kt.kind == RS_TY_STRUCT && kt.id >= 0 &&
         (size_t)kt.id < l->mod->struct_count &&
         lower_container_name_starts(l->mod->structs[kt.id].name,
                                     l->mod->structs[kt.id].name_len, "String")) ||
        (kt.kind == RS_TY_PTR && kt.id >= 0 &&
         (size_t)kt.id < l->mod->ptr_count &&
         (l->mod->ptrs[kt.id].elem_type == RS_TY_U8 ||
          l->mod->ptrs[kt.id].elem_type == RS_TY_SLICE ||
          (l->mod->ptrs[kt.id].elem_type == RS_TY_STRUCT &&
           l->mod->ptrs[kt.id].elem_struct_id >= 0 &&
           (size_t)l->mod->ptrs[kt.id].elem_struct_id < l->mod->struct_count &&
           lower_container_name_starts(
               l->mod->structs[l->mod->ptrs[kt.id].elem_struct_id].name,
               l->mod->structs[l->mod->ptrs[kt.id].elem_struct_id].name_len,
               "String"))))) {
        str_ptr_len(l, ke, kv, kd, kl);
    }
    if (kv_out) *kv_out = kv;
}
static void lower_map_key_view(Lower *l, const RsExpr *ke, Type kt,
                               Wire *kd, Wire *kl) {
    lower_map_key_view_ex(l, ke, kt, kd, kl, NULL);
}

static int lower_map_order_kind(Lower *l, Type kt) {
    if (lower_type_is_string_like(l, kt)) return 1;
    if (kt.kind == RS_TY_SLICE) return kt.elem == RS_TY_U8 ? 1 : 10;
    switch (kt.kind) {
    case RS_TY_BOOL: case RS_TY_U8: return 2;
    case RS_TY_U16: return 3;
    case RS_TY_U32: case RS_TY_CHAR: return 4;
    case RS_TY_U64: case RS_TY_USIZE: return 5;
    case RS_TY_I8: return 6;
    case RS_TY_I16: return 7;
    case RS_TY_I32: return 8;
    case RS_TY_I64: case RS_TY_ISIZE: return 9;
    default: return 10;
    }
}
static bool lower_map_install_cmp(Lower *l, Type kt, Wire handle) {
    char nm[1024];
    const char *tn = NULL;
    size_t tl = 0;
    if (kt.kind == RS_TY_STRUCT && kt.id >= 0 &&
        (size_t)kt.id < l->mod->struct_count) {
        tn = l->mod->structs[kt.id].name;
        tl = l->mod->structs[kt.id].name_len;
    } else if (kt.kind == RS_TY_ENUM && kt.id >= 0 &&
               (size_t)kt.id < l->mod->enum_count) {
        tn = l->mod->enums[kt.id].name;
        tl = l->mod->enums[kt.id].name_len;
    }
    if (!tn || tl + 5 >= sizeof(nm)) return false;
    memcpy(nm, tn, tl);
    memcpy(nm + tl, "__cmp", 5);
    size_t nl = tl + 5;
    for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
        const RsFn *fn = &l->mod->fns[fi];
        if (fn->name_len != nl || memcmp(fn->name, nm, nl) != 0 ||
            fn->param_count != 2)
            continue;
        if (l->fn_core[fi] < 0) continue;
        Wire faddr = node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                          WIRE_NONE, l->fn_core[fi]);
        Type p[2] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
        Wire a[2] = { handle, faddr };
        (void)call(l, true,
                   runtime_cfrt_fn(l, "cf_map_set_cmp",
                                   scalar(RS_TY_VOID), p, 2),
                   scalar(RS_TY_VOID), a, 2);
        return true;
    }
    return false;
}
static void lower_map_mark_order(Lower *l, const RsStructDef *csd,
                                 Type kt, Wire handle) {
    if (!lower_container_name_starts(csd->name, csd->name_len, "BTreeMap"))
        return;
    if (lower_map_install_cmp(l, kt, handle)) {
        Wire oa[2] = { handle, num(1) };
        (void)vec_cfrt_call(l, "cf_map_set_order", scalar(RS_TY_VOID), oa, 2);
        return;
    }
    int mode = lower_map_order_kind(l, kt);
    bool use_fields = false;
    unsigned nf = 0;
    Layout kl = layout(l, kt);
    int fkinds[8];
    unsigned foffs[8], fsizes[8];
    if (kt.kind == RS_TY_STRUCT && kt.id >= 0 &&
        (size_t)kt.id < l->mod->struct_count) {
        const RsStructDef *ksd = &l->mod->structs[kt.id];
        nf = (unsigned)ksd->field_count;
        if (nf > 0 && nf <= 8) {
            use_fields = true;
            for (unsigned fi = 0; fi < nf; fi++) {
                Type ft = field_type(&ksd->fields[fi]);
                int fk = lower_map_order_kind(l, ft);
                if (fk < 2 || fk > 9) { use_fields = false; break; }
                fkinds[fi] = fk;
                foffs[fi] = kl.offsets[fi];
                Layout fl = layout(l, ft);
                fsizes[fi] = fl.size ? fl.size : 8;
            }
        }
    } else if (kt.kind == RS_TY_TUPLE && kt.id >= 0 &&
               (size_t)kt.id < l->mod->tuple_count) {
        const RsTupleDef *ktd = &l->mod->tuples[kt.id];
        nf = (unsigned)ktd->count;
        if (nf > 0 && nf <= 8) {
            use_fields = true;
            for (unsigned fi = 0; fi < nf; fi++) {
                Type ft = tuple_elem_type(ktd, fi);
                int fk = lower_map_order_kind(l, ft);
                if (fk < 2 || fk > 9) { use_fields = false; break; }
                fkinds[fi] = fk;
                foffs[fi] = kl.offsets[fi];
                Layout fl = layout(l, ft);
                fsizes[fi] = fl.size ? fl.size : 8;
            }
        }
    }
    if (use_fields) mode = 100;
    Wire oa[2] = { handle, num(mode) };
    (void)vec_cfrt_call(l, "cf_map_set_order", scalar(RS_TY_VOID), oa, 2);
    if (use_fields) {
        for (unsigned fi = 0; fi < nf; fi++) {
            Wire fa[4] = { handle, num((int64_t)foffs[fi]),
                           num((int64_t)fsizes[fi]), num(fkinds[fi]) };
            (void)vec_cfrt_call(l, "cf_map_add_order_field",
                                scalar(RS_TY_VOID), fa, 4);
        }
    }
}
static Value enum_method(Lower *l, const RsExpr *e, Value a, Value *args);
static Value lower_invoke_on_value(Lower *l, const RsFn *fn, Value recv,
                                    const RsExprList *args) {
    if (l->count >= 250) return default_value(l, fn_ret_type(fn));
    static const char tmpname[] = "__cf_delegate_recv";
    size_t tmpn = sizeof(tmpname) - 1;
    unsigned li = l->count;
    Binding b;
    memset(&b, 0, sizeof(b));
    b.value = recv;
    b.live = WIRE_NONE;
    b.drop = -1;
    l->locals[li] = b;
    l->local_names[li] = tmpname;
    l->local_name_lens[li] = tmpn;
    l->count = li + 1;
    RsExpr rv;
    memset(&rv, 0, sizeof(rv));
    rv.kind = RS_EXPR_VAR;
    rv.span = l->span;
    rv.u.var.name = tmpname;
    rv.u.var.len = tmpn;
    rv.binding = li;
    rv.type = recv.type.kind;
    rv.struct_id = recv.type.id;
    rv.elem_type = recv.type.elem;
    rv.elem_struct_id = recv.type.elem_id;
    rv.array_len = recv.type.len;
    Value out = invoke(l, fn, &rv, args);
    l->count = li;
    return out;
}
static const RsFn *lower_dynamic_type_method(Lower *l, Type rt,
                                           const char *mname,
                                           size_t mlen,
                                           size_t argc) {
    if (!mname) return NULL;
    RsTypeKind ty = rt.kind;
    int sid = rt.id;
    for (int depth = 0; depth < 4 && ty == RS_TY_PTR && sid >= 0 &&
                        (size_t)sid < l->mod->ptr_count; depth++) {
        ty = l->mod->ptrs[sid].elem_type;
        sid = l->mod->ptrs[sid].elem_struct_id;
    }
    const char *tn = NULL;
    size_t tl = 0;
    if (ty == RS_TY_STRUCT && sid >= 0 &&
        (size_t)sid < l->mod->struct_count) {
        tn = l->mod->structs[sid].name;
        tl = l->mod->structs[sid].name_len;
    } else if (ty == RS_TY_ENUM && sid >= 0 &&
               (size_t)sid < l->mod->enum_count) {
        tn = l->mod->enums[sid].name;
        tl = l->mod->enums[sid].name_len;
    }
    if (!tn || tl + 2 + mlen >= 1024) return NULL;
    char nb[1024];
    memcpy(nb, tn, tl);
    nb[tl] = '_';
    nb[tl + 1] = '_';
    memcpy(nb + tl + 2, mname, mlen);
    size_t nl = tl + 2 + mlen;
    for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
        const RsFn *cf = &l->mod->fns[fi];
        if (cf->type_param_count > 0 || cf->generic_impl_body) continue;
        if (cf->name_len != nl || memcmp(cf->name, nb, nl) != 0) continue;
        if (cf->param_count != argc + 1) continue;
        return cf;
    }
    return NULL;
}
static Value lower_receiver_method(Lower *l, const RsExpr *e, Value a, Value *args);

static Value method(Lower *l, const RsExpr *e) {
    const RsExprList *list = &e->u.method_call.args;
        if (!e->callee &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "context") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "with_context")) &&
        list->count == 1 && e->u.method_call.receiver &&
        e->u.method_call.receiver->type == RS_TY_ENUM &&
        e->u.method_call.receiver->struct_id >= 0 &&
        (size_t)e->u.method_call.receiver->struct_id < l->mod->enum_count) {
        const RsEnumDef *ced = &l->mod->enums[e->u.method_call.receiver->struct_id];
        if (lower_container_name_starts(ced->name, ced->name_len, "Result") ||
            lower_container_name_starts(ced->name, ced->name_len, "Option")) {
            Value rv = expression(l, e->u.method_call.receiver);
            (void)expression(l, list->items[0]);
            return rv;
        }
    }
    if (list->count == 0 && expr_type(e).kind == RS_TY_ENUM &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "source") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "cause"))) {
        if (e->u.method_call.receiver)
            (void)expression(l, e->u.method_call.receiver);
        return default_value(l, expr_type(e));
    }

    /* Vec::swap has no lowered impl fn; fall through to the

     * container intercept below. */

    bool vec_swap9 = named(e->u.method_call.name, e->u.method_call.name_len, "swap") &&

        list->count == 2 && e->u.method_call.receiver &&

        e->u.method_call.receiver->type == RS_TY_STRUCT &&

        e->u.method_call.receiver->struct_id >= 0 &&

        (size_t)e->u.method_call.receiver->struct_id < l->mod->struct_count &&

        lower_container_name_starts(

            l->mod->structs[e->u.method_call.receiver->struct_id].name,

            l->mod->structs[e->u.method_call.receiver->struct_id].name_len, "Vec");


    /* String::clone via the core template loses the stored length
     * (its struct lit only initializes the handle field); the
     * container/PTR clone intercepts below copy the whole frame.
     * Bypass the callee invoke like Vec::swap. */
    /* PathBuf::extend resolves to a trait callee with no useful body;
     * the PathBuf container intercept below implements it via push. */
    bool path_extend9 = false;
    if (named(e->u.method_call.name, e->u.method_call.name_len, "extend") &&
        list->count == 1 && e->u.method_call.receiver) {
        const RsExpr *r9 = e->u.method_call.receiver;
        int sid9 = -1;
        if (r9->type == RS_TY_STRUCT) sid9 = r9->struct_id;
        else if (r9->type == RS_TY_PTR && r9->struct_id >= 0 &&
                 (size_t)r9->struct_id < l->mod->ptr_count)
            sid9 = l->mod->ptrs[r9->struct_id].elem_struct_id;
        if (sid9 >= 0 && (size_t)sid9 < l->mod->struct_count) {
            const RsStructDef *sd9 = &l->mod->structs[sid9];
            if (sd9->name_len >= 7 &&
                memcmp(sd9->name + sd9->name_len - 7, "PathBuf", 7) == 0)
                path_extend9 = true;
        }
    }
        bool str_clone9 = false;
    if (named(e->u.method_call.name, e->u.method_call.name_len, "clone") &&
        list->count == 0 && e->u.method_call.receiver) {
        const RsExpr *r9 = e->u.method_call.receiver;
        int sid9 = -1;
        if (r9->type == RS_TY_STRUCT) sid9 = r9->struct_id;
        else if (r9->type == RS_TY_PTR && r9->struct_id >= 0 &&
                 (size_t)r9->struct_id < l->mod->ptr_count)
            sid9 = l->mod->ptrs[r9->struct_id].elem_struct_id;
        if (sid9 >= 0 && (size_t)sid9 < l->mod->struct_count &&
            lower_struct_is_string_like(&l->mod->structs[sid9]))
            str_clone9 = true;
    }

    if ((named(e->u.method_call.name, e->u.method_call.name_len, "unwrap") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "expect")) &&
        e->type == RS_TY_ARRAY && list->count <= 1 &&
        e->u.method_call.receiver &&
        e->u.method_call.receiver->kind == RS_EXPR_METHOD_CALL &&
        named(e->u.method_call.receiver->u.method_call.name,
              e->u.method_call.receiver->u.method_call.name_len, "try_into") &&
        e->u.method_call.receiver->u.method_call.receiver) {
        Value sv = expression(l, e->u.method_call.receiver->u.method_call.receiver);
        Type st;
        Wire data = WIRE_NONE, len = num(0);
        Type et = scalar(RS_TY_U8);
        if (lower_slice_view(l, sv, &st, &data, &len, &et)) {
            if (data == WIRE_NONE) data = sv.w;
            return (Value){expr_type(e), data, WIRE_NONE};
        }
    }
    if ((named(e->u.method_call.name, e->u.method_call.name_len, "as_chunks") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_chunks_mut")) &&
        list->count == 0 && e->u.method_call.receiver) {
        Value rv = expression(l, e->u.method_call.receiver);
        Type st;
        Wire data = WIRE_NONE, len = num(0);
        Type et = scalar(RS_TY_U8);
        if (!lower_slice_view(l, rv, &st, &data, &len, &et)) {
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
            return default_value(l, expr_type(e));
        }
        if (data == WIRE_NONE) data = num(0);
        size_t nconst = e->explicit_consts[0] ? e->explicit_consts[0] : 1;
        Type rt = expr_type(e);
        Type t0 = scalar(RS_TY_SLICE), t1 = scalar(RS_TY_SLICE);
        if (rt.kind == RS_TY_TUPLE && rt.id >= 0 &&
            (size_t)rt.id < l->mod->tuple_count) {
            t0 = tuple_elem_type(&l->mod->tuples[rt.id], 0);
            t1 = tuple_elem_type(&l->mod->tuples[rt.id], 1);
        }
        unsigned esz = layout(l, et).size;
        if (!esz) esz = 1;
        Wire count = num((int64_t)nconst);
        Wire q = op2(OP_UDIV, len, count);
        Wire rem = op2(OP_UMOD, len, count);
        Wire tail_bytes = op2(OP_MUL, q, num((int64_t)nconst * (int64_t)esz));
        Wire tail_ptr = op2(OP_ADD, data, tail_bytes);
        Wire dest = frame(l, rt);
        Layout rl = layout(l, rt);
        put(l, dest, (int)rl.offsets[0], (Value){t0, data, q});
        put(l, dest, (int)rl.offsets[1], (Value){t1, tail_ptr, rem});
        return value(rt, dest);
    }
    if (list->count == 0 && e->u.method_call.receiver &&
        e->u.method_call.receiver->type == RS_TY_STRUCT &&
        e->u.method_call.receiver->struct_id >= 0 &&
        (size_t)e->u.method_call.receiver->struct_id < l->mod->struct_count &&
        lower_container_name_starts(
            l->mod->structs[e->u.method_call.receiver->struct_id].name,
            l->mod->structs[e->u.method_call.receiver->struct_id].name_len,
            "Utf8Chunk") &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "valid") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "invalid"))) {
        bool is_valid = named(e->u.method_call.name, e->u.method_call.name_len, "valid");
        Value rv = expression(l, e->u.method_call.receiver);
        int csid = e->u.method_call.receiver->struct_id;
        Type rt = expr_type(e);
        int fid = is_valid ? 0 : 1;
        const RsStructDef *csd = &l->mod->structs[csid];
        if (fid < (int)csd->field_count)
            return fetch(l, rt, rv.w,
                         (int)layout(l, type(RS_TY_STRUCT, csid)).offsets[fid]);
        return default_value(l, rt);
    }
    if (!e->callee && !vec_swap9 && !str_clone9 && !path_extend9) {
        const RsFn *dfn = lower_dynamic_type_method(
            l, e->u.method_call.receiver ? expr_type(e->u.method_call.receiver)
                                         : (Type){RS_TY_UNKNOWN, -1, 0, 0, 0},
            e->u.method_call.name, e->u.method_call.name_len,
            e->u.method_call.args.count);
        if (dfn) ((RsExpr *)e)->callee = dfn;
    }
    if (e->callee && !vec_swap9 && !str_clone9 && !path_extend9) {
        if (named(e->u.method_call.name, e->u.method_call.name_len, "get_key_value") ||
            named(e->u.method_call.name, e->u.method_call.name_len, "range")) {
        }
        const RsExpr *recv0 = e->u.method_call.receiver;
        bool iter_recv = recv0 && recv0->type == RS_TY_STRUCT &&
                         recv0->struct_id >= 0 &&
                         (size_t)recv0->struct_id < l->mod->struct_count &&
                         l->mod->structs[recv0->struct_id].iter_def > 0 &&
                         (!e->callee ||
                          /* Only iterator-proper methods may bypass a
                           * concrete callee: user trait methods on an
                           * iter struct (e.g. DigitCollection::
                           * digit_iter from a blanket impl) must invoke
                           * their specialized copy, not iter_method's
                           * default-value fallback. */
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "next") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "next_back") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "count") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "sum") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "product") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "fold") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "try_fold") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "reduce") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "find") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "any") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "all") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "position") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "rposition") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "last") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "min") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "max") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "min_by") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "max_by") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "min_by_key") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "max_by_key") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "nth") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "map") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "filter") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "filter_map") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "flat_map") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "flatten") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "enumerate") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "zip") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "chain") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "take") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "skip") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "take_while") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "skip_while") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "scan") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "by_ref") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "clone") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "copied") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "cloned") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "rev") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "collect") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "size_hint") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "len") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "for_each") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "inspect") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "step_by") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "partition") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "unzip") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "is_sorted") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "is_sorted_by") ||
                          named(e->u.method_call.name,
                                e->u.method_call.name_len, "is_empty"));
        /* Dyn receivers (Box<dyn T>, &dyn T, dyn T values) must go
         * through dyn_method dispatch below: the checker-resolved
         * callee is a trait template whose self type is not the
         * boxed concrete value. */
        bool dyn_recv = false;
        if (recv0) {
            if (recv0->type == RS_TY_DYN) dyn_recv = true;
            else if (recv0->type == RS_TY_PTR && recv0->struct_id >= 0 &&
                     (size_t)recv0->struct_id < l->mod->ptr_count &&
                     l->mod->ptrs[recv0->struct_id].elem_type == RS_TY_DYN)
                dyn_recv = true;
            else if (recv0->type == RS_TY_STRUCT && recv0->struct_id >= 0 &&
                     (size_t)recv0->struct_id < l->mod->struct_count &&
                     l->mod->structs[recv0->struct_id].field_count >= 1 &&
                     l->mod->structs[recv0->struct_id].fields[0].type == RS_TY_DYN)
                dyn_recv = true;
        }
        if (!iter_recv && !dyn_recv) {
            return invoke(l, e->callee, e->u.method_call.receiver, list);
        }
        /* Iterator state is mutated in place; the by-value callee path
         * would copy the iterator struct per call and lose progress.
         * Fall through to iter_method below. */
    }
    if (list->count == 1 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "read_line")) {
        Value av = expression(l, list->items[0]);
        Wire strp = av.w;
        if (av.type.kind == RS_TY_PTR && av.type.id >= 0 &&
            (size_t)av.type.id < l->mod->ptr_count) {
            const RsPtrDef *pd = &l->mod->ptrs[av.type.id];
            if (pd->elem_type == RS_TY_STRUCT && pd->elem_struct_id >= 0 &&
                (size_t)pd->elem_struct_id < l->mod->struct_count &&
                lower_container_name_starts(l->mod->structs[pd->elem_struct_id].name,
                                            l->mod->structs[pd->elem_struct_id].name_len,
                                            "String"))
                strp = av.w;
        }
        Type rp[1] = { scalar(RS_TY_PTR) };
        Wire ra[1] = { strp };
        Wire rc = call(l, true, runtime_cfrt_fn(l, "cf_rust_read_line",
                                                scalar(RS_TY_I64), rp, 1),
                       scalar(RS_TY_I64), ra, 1);
        Type rt = expr_type(e);
        Wire dest = frame(l, rt);
        if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int okv = rs_find_enum_variant(red, "Ok", 2);
            int errv = rs_find_enum_variant(red, "Err", 3);
            if (okv < 0) okv = 0;
            if (errv < 0) errv = 1;
            unsigned ok9 = label(), done9 = label();
            branch(OP_BRNZ, cmp(CC_GE, rc, num(0)), ok9);
            tag_store(l, dest, rt, num(errv));
            jump(done9);
            mark(ok9);
            tag_store(l, dest, rt, num(okv));
            Type pt = variant_type(&red->variants[okv]);
            put(l, dest, (int)layout(l, rt).offsets[0],
                convert(l, pt, value(scalar(RS_TY_I64), rc)));
            mark(done9);
        }
        return value(rt, dest);
    }
    Value a = expression(l, e->u.method_call.receiver);
    if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->ptr_count) {
        const RsPtrDef *apd9 = &l->mod->ptrs[a.type.id];
        if (apd9->elem_type == RS_TY_ARRAY && apd9->arr_elem_type != RS_TY_INFER &&
            apd9->arr_len > 0 &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "is_null") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "is_aligned") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "addr") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "expose_provenance") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "add") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "sub") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "offset") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "wrapping_add") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "wrapping_sub") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "wrapping_offset") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "byte_offset") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "byte_offset_from") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "cast") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "cast_mut") &&
            !named(e->u.method_call.name, e->u.method_call.name_len, "cast_const")) {
            Type at9 = { RS_TY_ARRAY, -1, apd9->arr_elem_type,
                         apd9->arr_elem_sid, apd9->arr_len };
            a.type = at9;
        }
    }
    if (!e->callee && a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->ptr_count &&
        l->mod->ptrs[a.type.id].elem_type != RS_TY_ENUM &&
        list->count <= 1 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "unwrap") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "expect"))) {
        for (size_t ai = 0; ai < list->count; ai++)
            (void)expression(l, list->items[ai]);
        return a;
    }
    {
        const char *rmn = e->u.method_call.name;
        size_t rml = e->u.method_call.name_len;
        bool ptr_intrinsic =
            named(rmn, rml, "is_null") || named(rmn, rml, "is_aligned") ||
            named(rmn, rml, "addr") || named(rmn, rml, "expose_provenance") ||
            named(rmn, rml, "add") || named(rmn, rml, "sub") ||
            named(rmn, rml, "offset") || named(rmn, rml, "wrapping_add") ||
            named(rmn, rml, "wrapping_sub") ||
            named(rmn, rml, "wrapping_offset") ||
            named(rmn, rml, "byte_offset") ||
            named(rmn, rml, "byte_offset_from") || named(rmn, rml, "cast") ||
            named(rmn, rml, "cast_mut") || named(rmn, rml, "cast_const") ||
            named(rmn, rml, "as_ptr") || named(rmn, rml, "as_mut_ptr");
        bool auto_deref = a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
                          (size_t)a.type.id < l->mod->ptr_count &&
                          !l->mod->ptrs[a.type.id].is_atomic &&
                          !l->mod->ptrs[a.type.id].is_raw &&
                          !ptr_intrinsic;
        if (!e->callee && auto_deref &&
            l->mod->ptrs[a.type.id].elem_type == RS_TY_STRUCT &&
            l->mod->ptrs[a.type.id].elem_struct_id >= 0 &&
            (size_t)l->mod->ptrs[a.type.id].elem_struct_id < l->mod->struct_count) {
            Type pt = type(RS_TY_STRUCT, l->mod->ptrs[a.type.id].elem_struct_id);
            a = fetch(l, pt, a.w, 0);
        }
    }
    if (!e->callee) {
        const RsFn *dfn = lower_dynamic_type_method(
            l, a.type, e->u.method_call.name, e->u.method_call.name_len,
            list->count);
        if (dfn) return invoke(l, dfn, e->u.method_call.receiver, list);
        if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
            (size_t)a.type.id < l->mod->struct_count) {
            const RsStructDef *wsd = &l->mod->structs[a.type.id];
            bool te_wrapper =
                lower_container_name_starts(wsd->name, wsd->name_len, "NoColor") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "Ansi") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "WriterInner") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "LossyStandardStream");
            if (te_wrapper && wsd->field_count >= 1) {
                Type ft = (wsd->is_instance && wsd->template_arg_count >= 1)
                    ? type(wsd->template_args[0], wsd->template_arg_sids[0])
                    : field_type(&wsd->fields[0]);
                if (wsd->is_instance && wsd->template_arg_count >= 1) {
                    ft.elem = wsd->template_arg_elem_types[0];
                    ft.elem_id = wsd->template_arg_elem_sids[0];
                    ft.len = wsd->template_arg_array_lens[0];
                }
                Layout wl = layout(l, a.type);
                Value inner = fetch(l, ft, a.w, (int)wl.offsets[0]);
                const RsFn *ifn = lower_dynamic_type_method(
                    l, ft, e->u.method_call.name, e->u.method_call.name_len,
                    list->count);
                if (ifn) return lower_invoke_on_value(l, ifn, inner, list);
            }
        }
    }
    if (list->count == 0 && a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        RS_STR_EQ(l->mod->structs[a.type.id].name,
                  l->mod->structs[a.type.id].name_len, "Utf8Error")) {
        Layout el = layout(l, a.type);
        const char *mn9 = e->u.method_call.name;
        size_t ml9 = e->u.method_call.name_len;
        if (named(mn9, ml9, "valid_up_to")) {
            Wire vup = load(scalar(RS_TY_USIZE), a.w, (int)el.offsets[0]);
            return value(scalar(RS_TY_USIZE), vup);
        }
        if (named(mn9, ml9, "error_len")) {
            Type rt = expr_type(e);
            const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                                    (size_t)rt.id < l->mod->enum_count)
                                       ? &l->mod->enums[rt.id] : NULL;
            Wire elen = load(scalar(RS_TY_I64), a.w, (int)el.offsets[1]);
            Wire dest = frame(l, rt);
            if (!red) return value(rt, dest);
            int sv = rs_find_enum_variant(red, "Some", 4);
            int nv = rs_find_enum_variant(red, "None", 4);
            unsigned some = label(), done = label();
            branch(OP_BRNZ, cmp(CC_GE, elen, num(0)), some);
            tag_store(l, dest, rt, num(nv));
            put(l, dest, (int)layout(l, rt).offsets[0],
                default_value(l, variant_type(&red->variants[nv])));
            jump(done);
            mark(some);
            tag_store(l, dest, rt, num(sv));
            put(l, dest, (int)layout(l, rt).offsets[0],
                convert(l, variant_type(&red->variants[sv]),
                        value(scalar(RS_TY_I64), elen)));
            mark(done);
            return value(rt, dest);
        }
    }
    if (list->count == 0 && a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        RS_STR_EQ(l->mod->structs[a.type.id].name,
                  l->mod->structs[a.type.id].name_len, "FromUtf8Error")) {
        Layout el = layout(l, a.type);
        const char *mn9 = e->u.method_call.name;
        size_t ml9 = e->u.method_call.name_len;
        Wire data = load(scalar(RS_TY_PTR), a.w, (int)el.offsets[0]);
        Wire dlen = load(scalar(RS_TY_USIZE), a.w, (int)el.offsets[1]);
        Wire vup = load(scalar(RS_TY_USIZE), a.w, (int)el.offsets[2]);
        Wire elen = load(scalar(RS_TY_I64), a.w, (int)el.offsets[3]);
        if (named(mn9, ml9, "as_bytes")) {
            Type rt = expr_type(e);
            return (Value){rt, data, dlen};
        }
        if (named(mn9, ml9, "into_bytes")) {
            Type rt = expr_type(e);
            int sid = rs_intern_slice(l->mod, RS_TY_U8, -1, false);
            Type st = type(RS_TY_SLICE, sid);
            Value sv = (Value){st, data, dlen};
            return vec_from_value(l, rt, scalar(RS_TY_U8), sv);
        }
        if (named(mn9, ml9, "utf8_error")) {
            Type rt = expr_type(e);
            if (rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
                (size_t)rt.id < l->mod->struct_count) {
                Layout uel = layout(l, rt);
                Wire uf = frame(l, rt);
                store(scalar(RS_TY_USIZE), uf, (int)uel.offsets[0], vup);
                store(scalar(RS_TY_I64), uf, (int)uel.offsets[1], elen);
                return value(rt, uf);
            }
            return default_value(l, rt);
        }
    }
    if (list->count == 0 &&
        ((a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
          (size_t)a.type.id < l->mod->struct_count &&
          lower_container_name_starts(l->mod->structs[a.type.id].name,
                                      l->mod->structs[a.type.id].name_len, "String")) ||
         (a.type.kind == RS_TY_SLICE &&
          (size_t)a.type.id < l->mod->slice_count &&
          l->mod->slices[a.type.id].elem_type == RS_TY_U8)) &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "trim") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "trim_start") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "trim_end"))) {
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
        Wire data = a.type.kind == RS_TY_STRUCT
                        ? load(scalar(RS_TY_PTR), a.w, 0) : a.w;
        Wire len = a.type.kind == RS_TY_STRUCT
                       ? load(scalar(RS_TY_USIZE), a.w, 8) : a.hi;
        int mode = named(e->u.method_call.name, e->u.method_call.name_len, "trim_start") ? 1 :
                   named(e->u.method_call.name, e->u.method_call.name_len, "trim_end") ? 2 : 0;
        Wire outlen = stack_bytes(l, 8, 8);
        Type mp[4] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                       scalar(RS_TY_I32), scalar(RS_TY_PTR) };
        Wire ma[4] = { data, len, num(mode), outlen };
        Wire res = call(l, true, runtime_cfrt_fn(l, "cf_rust_str_trim",
                                                 scalar(RS_TY_PTR), mp, 4),
                        scalar(RS_TY_PTR), ma, 4);
        Wire rlen = load(scalar(RS_TY_USIZE), outlen, 0);
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_SLICE)
            return (Value){rt, res, rlen};
        return value(rt, res);
    }
    if (a.type.kind == RS_TY_ENUM && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->enum_count) {
        const RsEnumDef *eed = &l->mod->enums[a.type.id];
        const char *emn = e->u.method_call.name;
        size_t eml = e->u.method_call.name_len;
        bool is_or_ins = list->count == 1 && named(emn, eml, "or_insert");
        bool is_or_ins_w = list->count == 1 && named(emn, eml, "or_insert_with");
        bool is_or_def = list->count == 0 && named(emn, eml, "or_default");
        bool is_and_mod = list->count == 1 && named(emn, eml, "and_modify");
        if ((is_or_ins || is_or_ins_w || is_or_def || is_and_mod) &&
            eed->name_len >= 13 &&
            memcmp(eed->name, "hash_map::Entry", 15) == 0) {
            int ov = rs_find_enum_variant(eed, "Occupied", 8);
            if (ov < 0) ov = 0;
            if ((size_t)ov < eed->variant_count && eed->variants[ov].has_payload) {
                Type pt = variant_type(&eed->variants[ov]);
                if (pt.kind == RS_TY_STRUCT && pt.id >= 0 &&
                    (size_t)pt.id < l->mod->struct_count &&
                    l->mod->structs[pt.id].template_arg_count >= 2) {
                    const RsStructDef *psd = &l->mod->structs[pt.id];
                    Type vt = type(psd->template_args[1],
                                   psd->template_arg_sids[1]);
                    vt.elem = psd->template_arg_elem_types[1];
                    vt.elem_id = psd->template_arg_elem_sids[1];
                    vt.len = psd->template_arg_array_lens[1];
                    Layout rl = layout(l, a.type);
                    Layout pl = layout(l, pt);
                    Wire pay = offset(a.w, (int)rl.offsets[0]);
                    Wire valp = load(scalar(RS_TY_PTR),
                                     offset(pay, (int)pl.offsets[3]), 0);
                    if (is_and_mod) {
                        int fid = find_fn_idx(l->mod, list->items[0]);
                        unsigned skip = label();
                        branch(OP_BRZ, valp, skip);
                        if (fid >= 0) {
                            Wire argv[1] = { valp };
                            (void)call_fn_value(l, fid, scalar(RS_TY_VOID),
                                                argv, 1);
                        }
                        mark(skip);
                        return a;
                    }
                    Wire handle = load(scalar(RS_TY_PTR),
                                       offset(pay, (int)pl.offsets[0]), 0);
                    Wire keyp = load(scalar(RS_TY_PTR),
                                     offset(pay, (int)pl.offsets[1]), 0);
                    Wire klen = load(scalar(RS_TY_USIZE),
                                     offset(pay, (int)pl.offsets[2]), 0);
                    Binding res = temporary(l, scalar(RS_TY_PTR));
                    set(l, res, value(scalar(RS_TY_PTR), num(0)));
                    unsigned have = label(), done = label();
                    branch(OP_BRNZ, cmp(CC_NE, valp, num(0)), have);
                    {
                        Value vv;
                        if (is_or_ins) {
                            vv = typed_expr(l, list->items[0], vt);
                        } else if (is_or_ins_w) {
                            int fid = find_fn_idx(l->mod, list->items[0]);
                            vv = fid >= 0
                                     ? call_fn_value(l, fid, vt, NULL, 0)
                                     : default_value(l, vt);
                        } else {
                            vv = default_value(l, vt);
                        }
                        Wire vbuf = frame(l, vt);
                        put(l, vbuf, 0, convert(l, vt, vv));
                        Wire old = frame(l, vt);
                        copy_bytes(old, WIRE_NONE, layout(l, vt).size);
                        Wire ia[5] = { handle, keyp, klen, vbuf, old };
                        (void)vec_cfrt_call(l, "cf_map_insert",
                                            scalar(RS_TY_U64), ia, 5);
                        Wire ga[3] = { handle, keyp, klen };
                        Wire np = vec_cfrt_call(l, "cf_map_get",
                                                scalar(RS_TY_PTR), ga, 3);
                        store(scalar(RS_TY_PTR),
                              offset(pay, (int)pl.offsets[3]), 0, np);
                        set(l, res, value(scalar(RS_TY_PTR), np));
                    }
                    jump(done);
                    mark(have);
                    set(l, res, value(scalar(RS_TY_PTR), valp));
                    mark(done);
                    return value(expr_type(e), get(l, res).w);
                }
            }
        }
    }
    if (list->count == 0 && a.type.kind == RS_TY_PTR &&
        expr_type(e).kind == RS_TY_PTR &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "unwrap") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "expect")))
        return a;
    /* JoinHandle::join() builds Result<T, Box<dyn Any>> from the eager
     * spawn state frame ([0]=panicked, [8]=result value). */
    if (named(e->u.method_call.name, e->u.method_call.name_len, "join") &&
        a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        RS_STR_PREFIX(l->mod->structs[a.type.id].name, l->mod->structs[a.type.id].name_len, "JoinHandle")) {
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int ok_v = rs_find_enum_variant(red, "Ok", 2);
            int err_v = rs_find_enum_variant(red, "Err", 3);
            if (ok_v >= 0 && err_v >= 0) {
                /* Deferred execution: if spawn only staged the call
                 * (state 0), replay it now under a panic guard and
                 * record Ok/Err in the inner frame. */
                Wire inner = load(scalar(RS_TY_PTR), a.w, 0);
                Wire st0 = load(scalar(RS_TY_I32), inner, 0);
                Wire dest = frame(l, rt);
                unsigned errlab = label(), donelab = label();
                unsigned have_res = label();
                branch(OP_BRNZ, cmp(CC_NE, st0, num(0)), have_res);
                {
                    Type pt = red->variants[ok_v].has_payload
                                  ? variant_type(&red->variants[ok_v])
                                  : scalar(RS_TY_VOID);
                    emit_thread_replay(l, a, pt);
                }
                mark(have_res);
                {
                    Wire inner3 = load(scalar(RS_TY_PTR), a.w, 0);
                    Wire st = load(scalar(RS_TY_I32), inner3, 0);
                    branch(OP_BRNZ, cmp(CC_EQ, st, num(2)), errlab);
                    tag_store(l, dest, rt, num(ok_v));
                    if (red->variants[ok_v].has_payload) {
                        Type pt = variant_type(&red->variants[ok_v]);
                        put(l, dest, layout(l, rt).offsets[0],
                            fetch(l, pt, inner3, 16));
                    }
                    jump(donelab);
                }
                mark(errlab);
                tag_store(l, dest, rt, num(err_v));
                mark(donelab);
                return value(rt, dest);
            }
        }
        return default_value(l, expr_type(e));
    }
    /* std::env::Args / process::Command / ExitStatus / io streams:
     * intercepted by receiver type name (no real impl fns). */
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&

        (size_t)a.type.id < l->mod->struct_count) {

        const RsStructDef *rsd9 = &l->mod->structs[a.type.id];

        const char *mn9 = e->u.method_call.name;

        size_t ml9 = e->u.method_call.name_len;

        bool is_args9 = RS_STR_EQ(rsd9->name, rsd9->name_len, "Args");
        bool is_argsos9 = RS_STR_EQ(rsd9->name, rsd9->name_len, "ArgsOs");

        bool is_cmd9 = RS_STR_EQ(rsd9->name, rsd9->name_len, "Command");
        bool is_child9 = RS_STR_EQ(rsd9->name, rsd9->name_len, "Child");
        bool is_childio9 = RS_STR_EQ(rsd9->name, rsd9->name_len, "ChildStdin") ||
                           RS_STR_EQ(rsd9->name, rsd9->name_len, "ChildStdout") ||
                           RS_STR_EQ(rsd9->name, rsd9->name_len, "ChildStderr");

        bool is_exit9 = RS_STR_EQ(rsd9->name, rsd9->name_len, "ExitStatus");

        bool is_out9 = (RS_STR_EQ(rsd9->name, rsd9->name_len, "Stdout")) ||
                       (RS_STR_EQ(rsd9->name, rsd9->name_len, "Stderr")) ||
                       (RS_STR_EQ(rsd9->name, rsd9->name_len, "StdoutLock")) ||
                       (RS_STR_EQ(rsd9->name, rsd9->name_len, "StderrLock"));
        bool is_err_out9 = (RS_STR_EQ(rsd9->name, rsd9->name_len, "Stderr")) ||
                           (RS_STR_EQ(rsd9->name, rsd9->name_len, "StderrLock"));
        bool is_in9 = RS_STR_EQ(rsd9->name, rsd9->name_len, "Stdin") ||
                      RS_STR_EQ(rsd9->name, rsd9->name_len, "StdinLock");
        if ((is_out9 || is_in9) && RS_STR_EQ(mn9, ml9, "is_terminal")) {
            int fd = is_in9 ? 0 : (is_err_out9 ? 2 : 1);
            Type ip[1] = { scalar(RS_TY_I32) };
            Wire ia[1] = { num(fd) };
            Wire tv = call(l, true,
                           runtime_cfrt_fn(l, "cf_rust_fd_isatty",
                                           scalar(RS_TY_I32), ip, 1),
                           scalar(RS_TY_I32), ia, 1);
            return value(scalar(RS_TY_BOOL), cmp(CC_NE, tv, num(0)));
        }
        if ((is_out9 || is_in9) && RS_STR_EQ(mn9, ml9, "lock"))
            return default_value(l, expr_type(e));
        if (is_out9 && RS_STR_EQ(mn9, ml9, "flush")) {
            Type rt = expr_type(e);
            if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                (size_t)rt.id < l->mod->enum_count) {
                const RsEnumDef *red9 = &l->mod->enums[rt.id];
                int okv9 = rs_find_enum_variant(red9, "Ok", 2);
                Wire dest9 = frame(l, rt);
                copy_bytes(dest9, WIRE_NONE, layout(l, rt).size);
                if (okv9 >= 0) tag_store(l, dest9, rt, num(okv9));
                return value(rt, dest9);
            }
            return default_value(l, rt);
        }

        if ((is_args9 || is_argsos9) && RS_STR_EQ(mn9, ml9, "collect")) {

            Type rt = expr_type(e);

            Wire cell9 = load(scalar(RS_TY_PTR), a.w, 0);

            Wire dest9 = frame(l, rt);

            int str_sid9 = rs_find_struct(l->mod, is_argsos9 ? "OsString" : "String",
                                          is_argsos9 ? 8 : 6);

            Type str_ty9 = type(RS_TY_STRUCT, str_sid9);

            vec_init_field(l, dest9, str_ty9, num(0));

            unsigned loop9 = label(), done9 = label();

            mark(loop9);

            Wire pos9 = load(scalar(RS_TY_I64), cell9, 0);

            Wire argc9 = call(l, true,

                                   runtime_cfrt_fn(l, "cf_rust_guest_argc",

                                                   scalar(RS_TY_I64), NULL, 0),

                                   scalar(RS_TY_I64), NULL, 0);

            branch(OP_BRNZ, cmp(CC_GE, pos9, argc9), done9);

            Type ap9[1] = { scalar(RS_TY_I32) };

            Wire aa9[1] = { pos9 };

            Wire s9 = call(l, true,

                              runtime_cfrt_fn(l, "cf_rust_guest_arg",

                                              scalar(RS_TY_PTR), ap9, 1),

                              scalar(RS_TY_PTR), aa9, 1);

            Type dp9[1] = { scalar(RS_TY_PTR) };

            Wire da9[1] = { s9 };

            Wire dup9 = call(l, true,

                                 runtime_cfrt_fn(l, "cf_rust_env_strdup",

                                                 scalar(RS_TY_PTR), dp9, 1),

                                 scalar(RS_TY_PTR), da9, 1);

            store(scalar(RS_TY_I64), cell9, 0, op2(OP_ADD, pos9, num(1)));

            Wire sd9 = frame(l, str_ty9);

            store(scalar(RS_TY_PTR), sd9, 0, dup9);
            {
                Wire one9[1] = { dup9 };
                store(scalar(RS_TY_USIZE), sd9, 8,
                      call(l, true, runtime_strlen(), scalar(RS_TY_USIZE), one9, 1));
            }

            vec_push_field(l, dest9, str_ty9, value(str_ty9, sd9));

            jump(loop9);

            mark(done9);

            return value(rt, dest9);

        }

        if ((is_args9 || is_argsos9) &&
            (RS_STR_EQ(mn9, ml9, "into_iter") || RS_STR_EQ(mn9, ml9, "map")) &&
            list->count <= 1) {
            return a;
        }
        if ((is_args9 || is_argsos9) && RS_STR_EQ(mn9, ml9, "skip") &&
            list->count == 1) {
            Value nv = expression(l, list->items[0]);
            Wire cell9 = load(scalar(RS_TY_PTR), a.w, 0);
            Wire pos9 = load(scalar(RS_TY_I64), cell9, 0);
            Wire n9 = convert(l, scalar(RS_TY_I64), nv).w;
            store(scalar(RS_TY_I64), cell9, 0, op2(OP_ADD, pos9, n9));
            return a;
        }
        if ((is_args9 || is_argsos9) && RS_STR_EQ(mn9, ml9, "next")) {

            Type rt = expr_type(e);

            Wire cell9 = load(scalar(RS_TY_PTR), a.w, 0);

            Wire pos9 = load(scalar(RS_TY_I64), cell9, 0);

            Wire argc9 = call(l, true,

                               runtime_cfrt_fn(l, "cf_rust_guest_argc",

                                               scalar(RS_TY_I64), NULL, 0),

                               scalar(RS_TY_I64), NULL, 0);

            Wire dest9 = frame(l, rt);

            unsigned none9 = label(), done9 = label();

            branch(OP_BRNZ, cmp(CC_GE, pos9, argc9), none9);

            Type ap9[1] = { scalar(RS_TY_I32) };

            Wire aa9[1] = { pos9 };

            Wire s9 = call(l, true,

                          runtime_cfrt_fn(l, "cf_rust_guest_arg",

                                          scalar(RS_TY_PTR), ap9, 1),

                          scalar(RS_TY_PTR), aa9, 1);

            Type dp9[1] = { scalar(RS_TY_PTR) };

            Wire da9[1] = { s9 };

            Wire dup9 = call(l, true,

                             runtime_cfrt_fn(l, "cf_rust_env_strdup",

                                             scalar(RS_TY_PTR), dp9, 1),

                             scalar(RS_TY_PTR), da9, 1);

            store(scalar(RS_TY_I64), cell9, 0, op2(OP_ADD, pos9, num(1)));

            if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&

                (size_t)rt.id < l->mod->enum_count) {

                const RsEnumDef *ed9 = &l->mod->enums[rt.id];

                int some9 = rs_find_enum_variant(ed9, "Some", 4);

                if (some9 >= 0) {

                    Type pt9 = variant_type(&ed9->variants[some9]);

                    Wire sd9 = frame(l, pt9);

                    store(scalar(RS_TY_PTR), sd9, 0, dup9);
                    {
                        Wire one9[1] = { dup9 };
                        store(scalar(RS_TY_USIZE), sd9, 8,
                              call(l, true, runtime_strlen(), scalar(RS_TY_USIZE), one9, 1));
                    }

                    tag_store(l, dest9, rt, num(some9));

                    put(l, dest9, layout(l, rt).offsets[0], value(pt9, sd9));

                }

            }

            jump(done9);

            mark(none9);

            if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&

                (size_t)rt.id < l->mod->enum_count) {

                const RsEnumDef *ed9 = &l->mod->enums[rt.id];

                int nonev9 = rs_find_enum_variant(ed9, "None", 4);

                if (nonev9 >= 0) tag_store(l, dest9, rt, num(nonev9));

            }

            mark(done9);

            return value(rt, dest9);

        }

        if ((is_args9 || is_argsos9) && ((RS_STR_EQ(mn9, ml9, "len")) ||
                         (RS_STR_EQ(mn9, ml9, "count")))) {

            Wire cell9 = load(scalar(RS_TY_PTR), a.w, 0);

            Wire pos9 = load(scalar(RS_TY_I64), cell9, 0);

            Wire argc9 = call(l, true,

                               runtime_cfrt_fn(l, "cf_rust_guest_argc",

                                               scalar(RS_TY_I64), NULL, 0),

                               scalar(RS_TY_I64), NULL, 0);

            if (ml9 == 5) store(scalar(RS_TY_I64), cell9, 0, argc9);

            return value(scalar(RS_TY_USIZE), op2(OP_SUB, argc9, pos9));

        }

        if (is_exit9 && RS_STR_EQ(mn9, ml9, "success")) {

            Wire code9 = load(scalar(RS_TY_I32), a.w, 0);

            return value(scalar(RS_TY_BOOL), cmp(CC_EQ, code9, num(0)));

        }

        if (is_exit9 && RS_STR_EQ(mn9, ml9, "code")) {

            Type rt9 = expr_type(e);

            Wire code9 = load(scalar(RS_TY_I32), a.w, 0);

            if (rt9.kind == RS_TY_ENUM && rt9.id >= 0 &&
                (size_t)rt9.id < l->mod->enum_count) {

                const RsEnumDef *ed9 = &l->mod->enums[rt9.id];

                int sv9 = rs_find_enum_variant(ed9, "Some", 4);

                Wire dest9 = frame(l, rt9);

                tag_store(l, dest9, rt9, num(sv9 >= 0 ? sv9 : 0));

                if (sv9 >= 0 && ed9->variants[sv9].has_payload)

                    put(l, dest9, (int)layout(l, rt9).offsets[0],
                        convert(l, variant_type(&ed9->variants[sv9]),
                                value(scalar(RS_TY_I32), code9)));

                return value(rt9, dest9);

            }

            return value(scalar(RS_TY_I32), code9);

        }

        if (RS_STR_EQ(rsd9->name, rsd9->name_len, "Backtrace") &&
            RS_STR_EQ(mn9, ml9, "status")) {
            int beid = rs_find_enum(l->mod, "BacktraceStatus", 15);
            if (beid >= 0 && (size_t)beid < l->mod->enum_count) {
                int dv = rs_find_enum_variant(&l->mod->enums[beid], "Disabled", 8);
                if (dv < 0) dv = 0;
                return value(type(RS_TY_ENUM, beid), num(dv));
            }
            return default_value(l, expr_type(e));
        }
        if (is_cmd9 && RS_STR_EQ(mn9, ml9, "arg") &&

            list->count >= 1) {

            Wire cmd9 = load(scalar(RS_TY_PTR), a.w, 0);

            Value av9 = expression(l, list->items[0]);

            Wire data9 = WIRE_NONE, len9 = WIRE_NONE;

            str_ptr_len(l, list->items[0], av9, &data9, &len9);

            Type ap9[3] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR),

                             scalar(RS_TY_USIZE) };

            Wire aa9[3] = { cmd9, data9, len9 };

            (void)call(l, true,

                       runtime_cfrt_fn(l, "cf_rust_command_arg",

                                       scalar(RS_TY_VOID), ap9, 3),

                       scalar(RS_TY_VOID), aa9, 3);

            return a;

        }

        if (is_cmd9 &&
            (RS_STR_EQ(mn9, ml9, "env") ||
             RS_STR_EQ(mn9, ml9, "env_remove") ||
             RS_STR_EQ(mn9, ml9, "env_clear") ||
             RS_STR_EQ(mn9, ml9, "current_dir") ||
             RS_STR_EQ(mn9, ml9, "stdin") ||
             RS_STR_EQ(mn9, ml9, "stdout") ||
             RS_STR_EQ(mn9, ml9, "stderr") ||
             RS_STR_EQ(mn9, ml9, "process_group"))) {
            for (size_t ai9 = 0; ai9 < list->count; ai9++)
                (void)expression(l, list->items[ai9]);
            return a;
        }
        if (is_cmd9 && ((RS_STR_EQ(mn9, ml9, "args") ||
                         RS_STR_EQ(mn9, ml9, "args_os"))) && list->count >= 1) {
            Wire cmd9 = load(scalar(RS_TY_PTR), a.w, 0);
            Value argv9 = expression(l, list->items[0]);
            Wire data9 = WIRE_NONE, len9 = WIRE_NONE;
            Type et9 = scalar(RS_TY_U8);
            bool have9 = lower_slice_view(l, argv9, NULL, &data9, &len9, &et9);
            if (!have9) {
                Type vet9;
                if (lower_vec_info(l, argv9.type, &vet9)) {
                    Wire vh9 = load(scalar(RS_TY_PTR), argv9.w, 0);
                    data9 = vec_data_of(l, vh9);
                    len9 = vec_len_of(l, vh9);
                    et9 = vet9;
                    have9 = true;
                } else if (argv9.type.kind == RS_TY_PTR && argv9.type.id >= 0 &&
                           (size_t)argv9.type.id < l->mod->ptr_count &&
                           l->mod->ptrs[argv9.type.id].elem_type == RS_TY_STRUCT) {
                    int sid9 = l->mod->ptrs[argv9.type.id].elem_struct_id;
                    if (sid9 >= 0 &&
                        lower_vec_info(l, type(RS_TY_STRUCT, sid9), &vet9)) {
                        Wire vh9 = load(scalar(RS_TY_PTR), argv9.w, 0);
                        data9 = vec_data_of(l, vh9);
                        len9 = vec_len_of(l, vh9);
                        et9 = vet9;
                        have9 = true;
                    }
                }
            }
            if (have9 && len9 != WIRE_NONE) {
                Wire idx_slot = new_slot(l, scalar(RS_TY_USIZE));
                write_slot(idx_slot, num(0));
                unsigned loop9 = label(), done9 = label();
                mark(loop9);
                Wire idx9 = read_slot(scalar(RS_TY_USIZE), idx_slot);
                branch(OP_BRNZ, cmp(CC_GE, idx9, len9), done9);
                Value ev9 = fetch(l, et9, indexed(l, data9, et9, idx9), 0);
                Wire ed9 = WIRE_NONE, el9 = WIRE_NONE;
                str_ptr_len(l, NULL, ev9, &ed9, &el9);
                Type ap9[3] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR),
                                scalar(RS_TY_USIZE) };
                Wire aa9[3] = { cmd9, ed9, el9 };
                (void)call(l, true,
                           runtime_cfrt_fn(l, "cf_rust_command_arg",
                                           scalar(RS_TY_VOID), ap9, 3),
                           scalar(RS_TY_VOID), aa9, 3);
                write_slot(idx_slot, op2(OP_ADD, idx9, num(1)));
                jump(loop9);
                mark(done9);
            }
            return a;
        }
        if (is_cmd9 && ((RS_STR_EQ(mn9, ml9, "output")) ||

                        (RS_STR_EQ(mn9, ml9, "status")))) {

            bool want_output9 = ml9 == 6 && mn9[0] == 'o';

            Type rt = expr_type(e);

            Wire cmd9 = load(scalar(RS_TY_PTR), a.w, 0);

            Wire st9 = frame(l, scalar(RS_TY_I32));

            Wire outp9 = frame(l, scalar(RS_TY_PTR));

            Wire olen9 = frame(l, scalar(RS_TY_USIZE));

            Wire errp9 = frame(l, scalar(RS_TY_PTR));

            Wire elen9 = frame(l, scalar(RS_TY_USIZE));

            store(scalar(RS_TY_PTR), outp9, 0, num(0));

            store(scalar(RS_TY_USIZE), olen9, 0, num(0));

            store(scalar(RS_TY_PTR), errp9, 0, num(0));

            store(scalar(RS_TY_USIZE), elen9, 0, num(0));

            Type rp9[7] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR),

                             scalar(RS_TY_PTR), scalar(RS_TY_PTR),

                             scalar(RS_TY_PTR), scalar(RS_TY_PTR),

                             scalar(RS_TY_I32) };

            Wire ra9[7] = { cmd9, st9, outp9, olen9, errp9, elen9,

                           num(want_output9 ? 1 : 0) };

            Wire rc9 = call(l, true,

                            runtime_cfrt_fn(l, "cf_rust_command_run",

                                            scalar(RS_TY_I32), rp9, 7),

                            scalar(RS_TY_I32), ra9, 7);

            Wire dest9 = frame(l, rt);

            unsigned ok9 = label(), done9 = label();

            branch(OP_BRNZ, cmp(CC_EQ, rc9, num(0)), ok9);

            if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&

                (size_t)rt.id < l->mod->enum_count) {

                const RsEnumDef *ed9 = &l->mod->enums[rt.id];

                int err9 = rs_find_enum_variant(ed9, "Err", 3);

                if (err9 >= 0) tag_store(l, dest9, rt, num(err9));

            }

            jump(done9);

            mark(ok9);

            if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&

                (size_t)rt.id < l->mod->enum_count) {

                const RsEnumDef *ed9 = &l->mod->enums[rt.id];

                int okv9 = rs_find_enum_variant(ed9, "Ok", 2);

                if (okv9 >= 0) {

                    Type pt9 = variant_type(&ed9->variants[okv9]);

                    Wire code9 = load(scalar(RS_TY_I32), st9, 0);

                    if (want_output9 && pt9.kind == RS_TY_STRUCT &&

                        pt9.id >= 0 &&

                        (size_t)pt9.id < l->mod->struct_count) {

                        const RsStructDef *osd9 = &l->mod->structs[pt9.id];

                        Wire od9 = frame(l, pt9);

                        Layout ol9 = layout(l, pt9);

                        for (size_t fi9 = 0; fi9 < osd9->field_count && fi9 < 3; fi9++) {

                            Type ft9 = field_type(&osd9->fields[fi9]);

                            Wire fd9 = frame(l, ft9);

                            if (fi9 == 0) {

                                store(scalar(RS_TY_I32), fd9, 0, code9);

                            } else {

                                Wire bp9 = load(scalar(RS_TY_PTR),

                                                fi9 == 1 ? outp9 : errp9, 0);

                                Wire bl9 = load(scalar(RS_TY_USIZE),

                                                fi9 == 1 ? olen9 : elen9, 0);

                                Type ip9[3] = { scalar(RS_TY_PTR),

                                                 scalar(RS_TY_USIZE),

                                                 scalar(RS_TY_USIZE) };

                                store(scalar(RS_TY_PTR), fd9, 0, num(0));

                                Wire ia9[3] = { fd9, num(1), num(0) };

                                (void)call(l, true,

                                           runtime_cfrt_fn(l, "cf_vec_init",

                                                           scalar(RS_TY_VOID),

                                                           ip9, 3),

                                           scalar(RS_TY_VOID), ia9, 3);

                                Type bp9t[3] = { scalar(RS_TY_PTR),

                                                  scalar(RS_TY_PTR),

                                                  scalar(RS_TY_USIZE) };

                                Wire ba9[3] = { fd9, bp9, bl9 };

                                (void)call(l, true,

                                           runtime_cfrt_fn(l,

                                                           "cf_rust_vec_from_bytes",

                                                           scalar(RS_TY_VOID),

                                                           bp9t, 3),

                                           scalar(RS_TY_VOID), ba9, 3);

                            }

                            put(l, od9, ol9.offsets[fi9], value(ft9, fd9));

                        }

                        tag_store(l, dest9, rt, num(okv9));

                        put(l, dest9, layout(l, rt).offsets[0], value(pt9, od9));

                    } else {

                        Wire sd9 = frame(l, pt9);

                        store(scalar(RS_TY_I32), sd9, 0, code9);

                        tag_store(l, dest9, rt, num(okv9));

                        put(l, dest9, layout(l, rt).offsets[0], value(pt9, sd9));

                    }

                }

            }

            mark(done9);

            return value(rt, dest9);

        }

        if (is_cmd9 && RS_STR_EQ(mn9, ml9, "spawn")) {
            Type rt = expr_type(e);
            const RsEnumDef *red9 = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                                     (size_t)rt.id < l->mod->enum_count)
                                        ? &l->mod->enums[rt.id] : NULL;
            if (!red9) return default_value(l, rt);
            Wire cmd9 = load(scalar(RS_TY_PTR), a.w, 0);
            Wire outfd = frame(l, scalar(RS_TY_PTR));
            Wire errfd = frame(l, scalar(RS_TY_PTR));
            store(scalar(RS_TY_PTR), outfd, 0, num(-1));
            store(scalar(RS_TY_PTR), errfd, 0, num(-1));
            Type sp9[3] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
            Wire sa9[3] = { cmd9, outfd, errfd };
            Wire childh = call(l, true,
                               runtime_cfrt_fn(l, "cf_rust_command_spawn",
                                               scalar(RS_TY_PTR), sp9, 3),
                               scalar(RS_TY_PTR), sa9, 3);
            int okv9 = rs_find_enum_variant(red9, "Ok", 2);
            int errv9 = rs_find_enum_variant(red9, "Err", 3);
            if (okv9 < 0) okv9 = 0;
            if (errv9 < 0) errv9 = 1;
            Wire dest9 = frame(l, rt);
            copy_bytes(dest9, WIRE_NONE, layout(l, rt).size);
            unsigned ok9 = label(), done9 = label();
            branch(OP_BRNZ, childh, ok9);
            tag_store(l, dest9, rt, num(errv9));
            jump(done9);
            mark(ok9);
            tag_store(l, dest9, rt, num(okv9));
            if (red9->variants[okv9].has_payload) {
                Type ct9 = variant_type(&red9->variants[okv9]);
                int csid9 = red9->variants[okv9].payload_struct_id;
                if (ct9.kind == RS_TY_STRUCT && csid9 >= 0 &&
                    (size_t)csid9 < l->mod->struct_count) {
                    const RsStructDef *csd9 = &l->mod->structs[csid9];
                    Layout cl9 = layout(l, ct9);
                    Wire cf9 = frame(l, ct9);
                    copy_bytes(cf9, WIRE_NONE, layout(l, ct9).size);
                    for (size_t fi9 = 0; fi9 < csd9->field_count; fi9++) {
                        const RsStructField *cfld9 = &csd9->fields[fi9];
                        if (RS_STR_EQ(cfld9->name, cfld9->name_len, "__handle")) {
                            put(l, cf9, (int)cl9.offsets[fi9],
                                value(field_type(cfld9), childh));
                            continue;
                        }
                        Type ft9 = field_type(cfld9);
                        if (ft9.kind == RS_TY_ENUM && ft9.id >= 0 &&
                            (size_t)ft9.id < l->mod->enum_count) {
                            const RsEnumDef *fod9 = &l->mod->enums[ft9.id];
                            int fsome9 = rs_find_enum_variant(fod9, "Some", 4);
                            int fnone9 = rs_find_enum_variant(fod9, "None", 4);
                            Wire ff9 = frame(l, ft9);
                            copy_bytes(ff9, WIRE_NONE, layout(l, ft9).size);
                            bool is_stdout9 = RS_STR_EQ(cfld9->name, cfld9->name_len, "stdout");
                            bool is_stderr9 = RS_STR_EQ(cfld9->name, cfld9->name_len, "stderr");
                            if ((is_stdout9 || is_stderr9) && fsome9 >= 0 &&
                                fod9->variants[fsome9].has_payload) {
                                tag_store(l, ff9, ft9, num(fsome9));
                                Type iot9 = variant_type(&fod9->variants[fsome9]);
                                Wire iof9 = frame(l, iot9);
                                copy_bytes(iof9, WIRE_NONE, layout(l, iot9).size);
                                Wire fdv = load(scalar(RS_TY_PTR),
                                                is_stdout9 ? outfd : errfd, 0);
                                store(scalar(RS_TY_PTR), iof9, 0, fdv);
                                put(l, ff9, (int)layout(l, ft9).offsets[0],
                                    value(iot9, iof9));
                            } else if (fnone9 >= 0) {
                                tag_store(l, ff9, ft9, num(fnone9));
                            }
                            put(l, cf9, (int)cl9.offsets[fi9], value(ft9, ff9));
                        } else {
                            put(l, cf9, (int)cl9.offsets[fi9], default_value(l, ft9));
                        }
                    }
                    put(l, dest9, (int)layout(l, rt).offsets[0],
                        value(ct9, cf9));
                }
            }
            mark(done9);
            return value(rt, dest9);
        }
        if (is_child9 && RS_STR_EQ(mn9, ml9, "wait")) {
            int hoff9 = -1;
            if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
                (size_t)a.type.id < l->mod->struct_count) {
                const RsStructDef *csd9 = &l->mod->structs[a.type.id];
                Layout cl9 = layout(l, a.type);
                for (size_t fi9 = 0; fi9 < csd9->field_count; fi9++)
                    if (RS_STR_EQ(csd9->fields[fi9].name,
                                  csd9->fields[fi9].name_len, "__handle"))
                        hoff9 = (int)cl9.offsets[fi9];
            }
            Wire ch9 = hoff9 >= 0 ? load(scalar(RS_TY_PTR), a.w, hoff9) : num(0);
            Type wp9[1] = { scalar(RS_TY_PTR) };
            Wire wa9[1] = { ch9 };
            Wire code9 = call(l, true,
                              runtime_cfrt_fn(l, "cf_rust_child_wait",
                                              scalar(RS_TY_I32), wp9, 1),
                              scalar(RS_TY_I32), wa9, 1);
            Type rt9 = expr_type(e);
            const RsEnumDef *red9 = (rt9.kind == RS_TY_ENUM && rt9.id >= 0 &&
                                     (size_t)rt9.id < l->mod->enum_count)
                                        ? &l->mod->enums[rt9.id] : NULL;
            if (!red9) return default_value(l, rt9);
            int okv9 = rs_find_enum_variant(red9, "Ok", 2);
            if (okv9 < 0) okv9 = 0;
            Type pt9 = variant_type(&red9->variants[okv9]);
            Wire sf9 = frame(l, pt9);
            copy_bytes(sf9, WIRE_NONE, layout(l, pt9).size);
            store(scalar(RS_TY_I32), sf9, 0, code9);
            return lower_result_ok_value(l, rt9, value(pt9, sf9));
        }
        if (is_child9 && RS_STR_EQ(mn9, ml9, "kill")) {
            Wire ch9 = num(0);
            if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
                (size_t)a.type.id < l->mod->struct_count) {
                const RsStructDef *csd9 = &l->mod->structs[a.type.id];
                Layout cl9 = layout(l, a.type);
                for (size_t fi9 = 0; fi9 < csd9->field_count; fi9++)
                    if (RS_STR_EQ(csd9->fields[fi9].name,
                                  csd9->fields[fi9].name_len, "__handle"))
                        ch9 = load(scalar(RS_TY_PTR), a.w, (int)cl9.offsets[fi9]);
            }
            Type kp9[1] = { scalar(RS_TY_PTR) };
            Wire ka9[1] = { ch9 };
            (void)call(l, true,
                       runtime_cfrt_fn(l, "cf_rust_child_kill",
                                       scalar(RS_TY_I32), kp9, 1),
                       scalar(RS_TY_I32), ka9, 1);
            Type rt9 = expr_type(e);
            return lower_result_ok_value(l, rt9, unit());
        }
        if (is_childio9 && (RS_STR_EQ(mn9, ml9, "read") ||
                            RS_STR_EQ(mn9, ml9, "read_exact"))) {
            Wire fdptr9 = load(scalar(RS_TY_PTR), a.w, 0);
            Wire fdi9 = convert(l, scalar(RS_TY_I32),
                                value(scalar(RS_TY_PTR), fdptr9)).w;
            Type rt9 = expr_type(e);
            if (list->count < 1) return default_value(l, rt9);
            Value bv9 = expression(l, list->items[0]);
            Type st9; Wire data9 = WIRE_NONE, len9 = num(0); Type et9;
            if (!lower_slice_view(l, bv9, &st9, &data9, &len9, &et9)) {
                data9 = bv9.w; len9 = num(0);
            }
            Type rp9[3] = { scalar(RS_TY_I32), scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
            Wire ra9[3] = { fdi9, data9, len9 };
            Wire n9 = call(l, true,
                           runtime_cfrt_fn(l, "cf_rust_fd_read",
                                           scalar(RS_TY_I64), rp9, 3),
                           scalar(RS_TY_I64), ra9, 3);
            const RsEnumDef *red9 = (rt9.kind == RS_TY_ENUM && rt9.id >= 0 &&
                                     (size_t)rt9.id < l->mod->enum_count)
                                        ? &l->mod->enums[rt9.id] : NULL;
            if (!red9) return default_value(l, rt9);
            int okv9 = rs_find_enum_variant(red9, "Ok", 2);
            int errv9 = rs_find_enum_variant(red9, "Err", 3);
            if (okv9 < 0) okv9 = 0;
            if (errv9 < 0) errv9 = 1;
            Wire dest9 = frame(l, rt9);
            copy_bytes(dest9, WIRE_NONE, layout(l, rt9).size);
            unsigned ok9 = label(), done9 = label();
            branch(OP_BRNZ, cmp(CC_GE, n9, num(0)), ok9);
            tag_store(l, dest9, rt9, num(errv9));
            jump(done9);
            mark(ok9);
            tag_store(l, dest9, rt9, num(okv9));
            if (red9->variants[okv9].has_payload) {
                Type pt9 = variant_type(&red9->variants[okv9]);
                put(l, dest9, (int)layout(l, rt9).offsets[0],
                    convert(l, pt9, value(scalar(RS_TY_USIZE), n9)));
            }
            mark(done9);
            return value(rt9, dest9);
        }
        if (is_childio9 && RS_STR_EQ(mn9, ml9, "read_to_end")) {
            Wire fdptr9 = load(scalar(RS_TY_PTR), a.w, 0);
            Wire fdi9 = convert(l, scalar(RS_TY_I32),
                                value(scalar(RS_TY_PTR), fdptr9)).w;
            Type rt9 = expr_type(e);
            Wire outp9 = stack_bytes(l, 8, 8);
            Wire outl9 = stack_bytes(l, 8, 8);
            store(scalar(RS_TY_PTR), outp9, 0, num(0));
            store(scalar(RS_TY_USIZE), outl9, 0, num(0));
            Type rp9[3] = { scalar(RS_TY_I32), scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
            Wire ra9[3] = { fdi9, outp9, outl9 };
            Wire rc9 = call(l, true,
                            runtime_cfrt_fn(l, "cf_rust_fd_read_all",
                                            scalar(RS_TY_I32), rp9, 3),
                            scalar(RS_TY_I32), ra9, 3);
            Wire fp9 = load(scalar(RS_TY_PTR), outp9, 0);
            Wire fl9 = load(scalar(RS_TY_USIZE), outl9, 0);
            if (list->count >= 1) {
                Value ve9 = expression(l, list->items[0]);
                Type vb9[3] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
                Wire va9[3] = { ve9.w, fp9, fl9 };
                (void)call(l, true,
                           runtime_cfrt_fn(l, "cf_rust_vec_from_bytes",
                                           scalar(RS_TY_VOID), vb9, 3),
                           scalar(RS_TY_VOID), va9, 3);
            }
            if (rc9 == WIRE_NONE) return default_value(l, rt9);
            return lower_result_ok_value(l, rt9,
                                         value(scalar(RS_TY_USIZE), fl9));
        }
        if (is_childio9 && (RS_STR_EQ(mn9, ml9, "write") ||
                            RS_STR_EQ(mn9, ml9, "write_all"))) {
            Wire fdptr9 = load(scalar(RS_TY_PTR), a.w, 0);
            Wire fdi9 = convert(l, scalar(RS_TY_I32),
                                value(scalar(RS_TY_PTR), fdptr9)).w;
            Type rt9 = expr_type(e);
            if (list->count < 1) return default_value(l, rt9);
            Value wv9 = expression(l, list->items[0]);
            Wire wd9 = WIRE_NONE, wl9 = WIRE_NONE;
            str_ptr_len(l, list->items[0], wv9, &wd9, &wl9);
            Type wp9[3] = { scalar(RS_TY_I32), scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
            Wire wa9[3] = { fdi9, wd9, wl9 };
            Wire n9 = call(l, true,
                           runtime_cfrt_fn(l, "cf_rust_fd_write",
                                           scalar(RS_TY_I64), wp9, 3),
                           scalar(RS_TY_I64), wa9, 3);
            if (named(mn9, ml9, "write_all"))
                return lower_result_ok_value(l, rt9, unit());
            return lower_result_ok_value(l, rt9,
                                         value(scalar(RS_TY_USIZE), n9));
        }
        if (is_childio9 && RS_STR_EQ(mn9, ml9, "flush")) {
            Type rt9 = expr_type(e);
            return lower_result_ok_value(l, rt9, unit());
        }
        if (is_out9 && ((RS_STR_EQ(mn9, ml9, "write")) ||
                        (RS_STR_EQ(mn9, ml9, "write_all"))) &&

            list->count >= 1) {

            Type rt = expr_type(e);

            Value av9 = expression(l, list->items[0]);

            Wire data9 = WIRE_NONE, len9 = WIRE_NONE;

            str_ptr_len(l, list->items[0], av9, &data9, &len9);

            int fd9 = is_err_out9 ? 2 : 1;

            Type wp9[3] = { scalar(RS_TY_I32), scalar(RS_TY_PTR),

                           scalar(RS_TY_USIZE) };

            Wire wa9[3] = { num(fd9), data9, len9 };

            Wire n9 = call(l, true,

                          runtime_cfrt_fn(l, "cf_rust_fd_write",

                                          scalar(RS_TY_I64), wp9, 3),

                          scalar(RS_TY_I64), wa9, 3);

            Wire dest9 = frame(l, rt);

            unsigned ok9 = label(), done9 = label();

            branch(OP_BRNZ, cmp(CC_GE, n9, num(0)), ok9);

            if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&

                (size_t)rt.id < l->mod->enum_count) {

                const RsEnumDef *ed9 = &l->mod->enums[rt.id];

                int err9 = rs_find_enum_variant(ed9, "Err", 3);

                if (err9 >= 0) tag_store(l, dest9, rt, num(err9));

            }

            jump(done9);

            mark(ok9);

            if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&

                (size_t)rt.id < l->mod->enum_count) {

                const RsEnumDef *ed9 = &l->mod->enums[rt.id];

                int okv9 = rs_find_enum_variant(ed9, "Ok", 2);

                if (okv9 >= 0) {

                    tag_store(l, dest9, rt, num(okv9));

                    Type pt9 = variant_type(&ed9->variants[okv9]);

                    put(l, dest9, layout(l, rt).offsets[0],

                        convert(l, pt9, value(scalar(RS_TY_USIZE), n9)));

                }

            }

            mark(done9);

            return value(rt, dest9);

        }

    }

    /* Structural Ord/Eq trait methods with no resolved callee
     * (derived implementations are not synthesized as functions):
     * compare via cmp_values/equal_values and wrap Ordering. */
    if (!e->callee && list->count == 1) {
        const char *mn2 = e->u.method_call.name;
        size_t ml2 = e->u.method_call.name_len;
        bool is_cmp_m = named(mn2, ml2, "cmp");
        bool is_pcmp_m = named(mn2, ml2, "partial_cmp");
        bool is_eq_m = named(mn2, ml2, "eq") || named(mn2, ml2, "ne");
        bool is_lt_m = named(mn2, ml2, "lt") || named(mn2, ml2, "le") ||
                       named(mn2, ml2, "gt") || named(mn2, ml2, "ge");
        Type at2 = a.type;
        Type et2 = at2;
        if (at2.kind == RS_TY_PTR && at2.id >= 0 &&
            (size_t)at2.id < l->mod->ptr_count)
            et2 = type(l->mod->ptrs[at2.id].elem_type,
                       l->mod->ptrs[at2.id].elem_struct_id);
        bool agg = et2.kind == RS_TY_STRUCT || et2.kind == RS_TY_ENUM ||
                   et2.kind == RS_TY_TUPLE || et2.kind == RS_TY_ARRAY;
        if ((is_cmp_m || is_pcmp_m || is_eq_m || is_lt_m) && agg) {
            Value bv2 = expression(l, list->items[0]);
            Value av2 = a, bv3 = bv2;
            if (at2.kind == RS_TY_PTR && av2.type.kind == RS_TY_PTR)
                av2 = fetch(l, et2, av2.w, 0);
            if (bv3.type.kind == RS_TY_PTR && bv3.type.kind == RS_TY_PTR &&
                bv3.type.id >= 0 &&
                (size_t)bv3.type.id < l->mod->ptr_count &&
                l->mod->ptrs[bv3.type.id].elem_type == et2.kind &&
                l->mod->ptrs[bv3.type.id].elem_struct_id == et2.id)
                bv3 = fetch(l, et2, bv3.w, 0);
            if (is_eq_m) {
                Wire eqw = equal_values(l, av2, bv3, et2);
                if (named(mn2, ml2, "ne")) eqw = op1(OP_LNOT, eqw);
                return value(scalar(RS_TY_BOOL), eqw);
            }
            Wire ord = cmp_values(l, av2, bv3, et2);
            if (is_lt_m) {
                Wire cond = named(mn2, ml2, "lt") ? cmp(CC_EQ, ord, num(0))
                            : named(mn2, ml2, "le") ? cmp(CC_NE, ord, num(2))
                            : named(mn2, ml2, "gt") ? cmp(CC_EQ, ord, num(2))
                                                     : cmp(CC_NE, ord, num(0));
                return value(scalar(RS_TY_BOOL), cond);
            }
            Type rt2 = expr_type(e);
            int oeid2 = rs_find_enum(l->mod, "Ordering", 8);
            if (oeid2 >= 0 && (size_t)oeid2 < l->mod->enum_count) {
                const RsEnumDef *oed2 = &l->mod->enums[oeid2];
                int lv = rs_find_enum_variant(oed2, "Less", 4);
                int ev = rs_find_enum_variant(oed2, "Equal", 5);
                int gv = rs_find_enum_variant(oed2, "Greater", 7);
                if (lv >= 0 && ev >= 0 && gv >= 0) {
                    /* Payload-free enum scalars carry the variant
                     * index, not the discriminant (the synthesized
                     * Ordering has discr 0 for every variant). */
                    Wire dv = mux(cmp(CC_EQ, ord, num(0)),
                                  num((int64_t)lv),
                                  mux(cmp(CC_EQ, ord, num(2)),
                                      num((int64_t)gv),
                                      num((int64_t)ev)));
                    Value ov = value(type(RS_TY_ENUM, oeid2), dv);
                    if (!is_pcmp_m) return ov;
                    if (rt2.kind == RS_TY_ENUM && rt2.id >= 0 &&
                        (size_t)rt2.id < l->mod->enum_count) {
                        const RsEnumDef *ped2 = &l->mod->enums[rt2.id];
                        int sv = rs_find_enum_variant(ped2, "Some", 4);
                        if (sv >= 0 && ped2->variants[sv].has_payload) {
                            Wire dest = frame(l, rt2);
                            tag_store(l, dest, rt2, num(sv));
                            put(l, dest, layout(l, rt2).offsets[0], ov);
                            return value(rt2, dest);
                        }
                    }
                    return ov;
                }
            }
        }
    }
    {
        bool vec_handled = false;
        Value vv = vec_method(l, e, a, list, &vec_handled);
        if (vec_handled) return vv;
    }
    /* Method calls on &Enum (e.g. `(&opt).unwrap()`) autoderef to the
     * enum value so Option/Result methods see an enum receiver. */
    while (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
           (size_t)a.type.id < l->mod->ptr_count &&
           !l->mod->ptrs[a.type.id].is_raw &&
           !l->mod->ptrs[a.type.id].is_atomic &&
           l->mod->ptrs[a.type.id].elem_type == RS_TY_ENUM &&
           l->mod->ptrs[a.type.id].elem_struct_id >= 0 &&
           (size_t)l->mod->ptrs[a.type.id].elem_struct_id < l->mod->enum_count) {
        Type et2 = type(RS_TY_ENUM, l->mod->ptrs[a.type.id].elem_struct_id);
        a = fetch(l, et2, a.w, 0);
    }
    /* Cell/UnsafeCell get/set/replace/take act on the heap cell. */
    {
        int cell_sid = -1;
        if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
            (size_t)a.type.id < l->mod->struct_count)
            cell_sid = a.type.id;
        else if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
                 (size_t)a.type.id < l->mod->ptr_count &&
                 l->mod->ptrs[a.type.id].elem_type == RS_TY_STRUCT)
            cell_sid = l->mod->ptrs[a.type.id].elem_struct_id;
        if (cell_sid >= 0 && (size_t)cell_sid < l->mod->struct_count) {
            const RsStructDef *csd4 = &l->mod->structs[cell_sid];
            bool is_unsafe_cell4 =
                RS_STR_PREFIX(csd4->name, csd4->name_len, "UnsafeCell") &&
                (csd4->name_len == 10 || csd4->name[10] == '_');
            bool is_cell4 =
                (RS_STR_PREFIX(csd4->name, csd4->name_len, "Cell") &&
                 (csd4->name_len == 4 || csd4->name[4] == '_')) ||
                is_unsafe_cell4;
            const char *cmn = e->u.method_call.name;
            size_t cml = e->u.method_call.name_len;
            bool c_get = RS_STR_EQ(cmn, cml, "get") && !list->count;
            bool c_get_mut = RS_STR_EQ(cmn, cml, "get_mut") && !list->count;
            bool c_set = RS_STR_EQ(cmn, cml, "set") && list->count == 1;
            bool c_replace = RS_STR_EQ(cmn, cml, "replace") && list->count == 1;
            bool c_take = RS_STR_EQ(cmn, cml, "take") && !list->count;
            bool c_into = RS_STR_EQ(cmn, cml, "into_inner") && !list->count;
            if (is_cell4 && csd4->field_count >= 1 &&
                (c_get || c_get_mut || c_set || c_replace || c_take || c_into)) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Type inner4 = csd4->is_instance && csd4->template_arg_count >= 1 &&
                              !rs_type_is_unresolved(csd4->template_args[0])
                                  ? type(csd4->template_args[0],
                                         csd4->template_arg_sids[0])
                                  : expr_type(e);
                Wire heap4 = load(scalar(RS_TY_PTR), a.w, 0);
                if (c_get_mut || (c_get && is_unsafe_cell4)) {
                    Type rt4 = expr_type(e);
                    return value(rt4.kind == RS_TY_PTR ? rt4
                                                       : scalar(RS_TY_PTR),
                                 heap4);
                }
                if (c_set) {
                    Value nv4 = typed_expr(l, list->items[0], inner4);
                    put(l, heap4, 0, convert(l, inner4, nv4));
                    return unit();
                }
                Value old4 = fetch(l, inner4, heap4, 0);
                if (c_replace) {
                    Value nv4 = typed_expr(l, list->items[0], inner4);
                    put(l, heap4, 0, convert(l, inner4, nv4));
                } else if (c_take) {
                    put(l, heap4, 0, default_value(l, inner4));
                }
                return old4;
            }
        }
    }
    /* Atomic operations act on the receiver place: read-modify-write the
     * stored value and return the previous one.  Ordering arguments are
     * accepted and ignored (single-threaded lowering). */
    {
        const RsExpr *recv = e->u.method_call.receiver;
        const char *mn = e->u.method_call.name;
        size_t ml = e->u.method_call.name_len;
        bool is_atomic_op =
            named(mn, ml, "load") || named(mn, ml, "store") ||
            named(mn, ml, "fetch_add") || named(mn, ml, "fetch_sub") ||
            named(mn, ml, "fetch_and") || named(mn, ml, "fetch_or") ||
            named(mn, ml, "fetch_xor") || named(mn, ml, "fetch_nand") ||
            (named(mn, ml, "swap") && list->count == 1) ||
            named(mn, ml, "compare_and_swap") ||
            named(mn, ml, "compare_exchange") ||
            named(mn, ml, "compare_exchange_weak");
        if (is_atomic_op && recv &&
            (recv->kind == RS_EXPR_VAR || recv->kind == RS_EXPR_FIELD ||
             recv->constant ||
             (recv->kind == RS_EXPR_UNARY &&
              recv->u.unary.op == RS_UN_DEREF))) {
            Wire addr = WIRE_NONE;
            unsigned off = 0;
            Type lt = a.type;
            bool use_binding = recv->kind == RS_EXPR_VAR && !recv->constant &&
                               recv->binding < l->count &&
                               l->locals[recv->binding].slots;
            Binding *bindp = use_binding ? &l->locals[recv->binding] : NULL;
            if (recv->kind == RS_EXPR_VAR && !recv->constant &&
                recv->binding < l->count &&
                !l->locals[recv->binding].memory &&
                !l->locals[recv->binding].slots &&
                l->locals[recv->binding].value.type.kind != RS_TY_VOID) {
                /* A direct SSA binding cannot be mutated through its wire;
                 * spill it to a frame so later reads observe atomic writes. */
                Binding *bp = &l->locals[recv->binding];
                Wire mem = frame(l, bp->value.type);
                put(l, mem, 0, bp->value);
                bp->value.w = mem;
                bp->memory = true;
            }
            bool atomic_wrapped = false;
            if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
                (size_t)a.type.id < l->mod->struct_count &&
                !use_binding) {
                const RsStructDef *awsd = &l->mod->structs[a.type.id];
                if (awsd->template_arg_count >= 1 &&
                    (lower_container_name_starts(awsd->name, awsd->name_len, "Arc") ||
                     lower_container_name_starts(awsd->name, awsd->name_len, "Rc") ||
                     lower_container_name_starts(awsd->name, awsd->name_len, "Box") ||
                     lower_container_name_starts(awsd->name, awsd->name_len, "Mutex") ||
                     lower_container_name_starts(awsd->name, awsd->name_len, "RefCell"))) {
                    Type wit = lower_shared_inner_type(awsd);
                    if ((wit.kind >= RS_TY_BOOL && wit.kind <= RS_TY_F64) ||
                        wit.kind == RS_TY_PTR) {
                        addr = load(scalar(RS_TY_PTR), a.w, 0);
                        off = 0;
                        lt = wit;
                        atomic_wrapped = true;
                    }
                }
            }
            if (!atomic_wrapped) {
                if (use_binding) lt = bindp->value.type;
                else lvalue_addr(l, recv, &addr, &off, &lt);
                if (lt.kind == RS_TY_PTR && lt.id >= 0 &&
                    (size_t)lt.id < l->mod->ptr_count &&
                    !l->mod->ptrs[lt.id].is_atomic)
                    lt = element(l, lt);
            }
            if ((lt.kind >= RS_TY_BOOL && lt.kind <= RS_TY_USIZE) ||
                lt.kind == RS_TY_PTR) {
                Value argvals[4];
                unsigned na = list->count < 4 ? list->count : 4;
                for (unsigned ai = 0; ai < na; ai++)
                    argvals[ai] = expression(l, list->items[ai]);
                Value cur = use_binding ? get(l, *bindp) : fetch(l, lt, addr, off);
                if (named(mn, ml, "load")) return convert(l, lt, cur);
                if (named(mn, ml, "store")) {
                    if (na >= 1) {
                        Value nv = convert(l, lt, argvals[0]);
                        if (use_binding) set(l, *bindp, nv);
                        else put(l, addr, off, nv);
                    }
                    return unit();
                }
                if (named(mn, ml, "fetch_add") || named(mn, ml, "fetch_sub") ||
                    named(mn, ml, "fetch_and") || named(mn, ml, "fetch_or") ||
                    named(mn, ml, "fetch_xor") || named(mn, ml, "fetch_nand")) {
                    RsBinaryOp bop = RS_BIN_ADD;
                    if (named(mn, ml, "fetch_sub")) bop = RS_BIN_SUB;
                    else if (named(mn, ml, "fetch_and")) bop = RS_BIN_BITAND;
                    else if (named(mn, ml, "fetch_or")) bop = RS_BIN_BITOR;
                    else if (named(mn, ml, "fetch_xor")) bop = RS_BIN_BITXOR;
                    Value nv = convert(l, lt, binary(l, bop, cur, argvals[0]));
                    if (named(mn, ml, "fetch_nand"))
                        nv = convert(l, lt, value(lt, op1(OP_LNOT, binary(l, RS_BIN_BITAND, cur, argvals[0]).w)));
                    if (use_binding) set(l, *bindp, nv);
                    else put(l, addr, off, nv);
                    return convert(l, lt, cur);
                }
                if (named(mn, ml, "swap")) {
                    if (na >= 1) {
                        Value nv = convert(l, lt, argvals[0]);
                        if (use_binding) set(l, *bindp, nv);
                        else put(l, addr, off, nv);
                    }
                    return convert(l, lt, cur);
                }
                if (named(mn, ml, "compare_and_swap")) {
                    if (na >= 2) {
                        Wire eq = binary(l, RS_BIN_EQ, cur,
                                         convert(l, lt, argvals[0])).w;
                        Wire keep = mux(eq, convert(l, lt, argvals[1]).w, cur.w);
                        if (use_binding) set(l, *bindp, value(lt, keep));
                        else put(l, addr, off, value(lt, keep));
                    }
                    return convert(l, lt, cur);
                }
                /* compare_exchange / compare_exchange_weak -> Result<T, T> */
                {
                    Type ot = expr_type(e);
                    if (na >= 2 && ot.kind == RS_TY_ENUM && ot.id >= 0 &&
                        (size_t)ot.id < l->mod->enum_count) {
                        const RsEnumDef *ed = &l->mod->enums[ot.id];
                        int ok_v = rs_find_enum_variant(ed, "Ok", 2);
                        int err_v = rs_find_enum_variant(ed, "Err", 3);
                        Wire dest = frame(l, ot);
                        Wire eq = binary(l, RS_BIN_EQ, cur,
                                         convert(l, lt, argvals[0])).w;
                        if (ok_v >= 0 && err_v >= 0) {
                            tag_store(l, dest, ot,
                                  mux(eq, num(ok_v), num(err_v)));
                            {
                                Value nv2 = value(lt, mux(eq, convert(l, lt, argvals[1]).w, cur.w));
                                if (use_binding) set(l, *bindp, nv2);
                                else put(l, addr, off, nv2);
                            }
                            Type pt = variant_type(&ed->variants[ok_v]);
                            put(l, dest, layout(l, ot).offsets[0],
                                convert(l, pt, value(lt, mux(eq, cur.w, cur.w))));
                        }
                        return value(ot, dest);
                    }
                    return cur;
                }
            }
        }
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        ((named(e->u.method_call.name, e->u.method_call.name_len, "send") &&
          lower_container_name_starts(l->mod->structs[a.type.id].name,
                                      l->mod->structs[a.type.id].name_len, "Sender")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "recv") &&
          lower_container_name_starts(l->mod->structs[a.type.id].name,
                                      l->mod->structs[a.type.id].name_len, "Receiver")))) {
        const RsStructDef *csd = &l->mod->structs[a.type.id];
        Type et = scalar(RS_TY_I64);
        if (csd->is_instance && csd->template_arg_count >= 1 &&
            !rs_type_is_unresolved(csd->template_args[0]))
            et = type(csd->template_args[0], csd->template_arg_sids[0]);
        Wire handle = load(scalar(RS_TY_PTR), a.w, 0);
        Type rt = expr_type(e);
        bool is_send = named(e->u.method_call.name, e->u.method_call.name_len, "send");
        if (is_send) {
            if ((rs_type_is_unresolved(et.kind) ||
                 (et.kind == RS_TY_I64 && et.id < 0)) && list->count >= 1) {
                Type at9 = expr_type(list->items[0]);
                if (!rs_type_is_unresolved(at9.kind) && at9.kind != RS_TY_VOID &&
                    !(at9.kind == et.kind && at9.id == et.id))
                    et = at9;
            }
            /* Zero-sized elements (e.g. ()) ride in synthetic i64
             * slots so queue byte-length/count math stays sane. */
            Type stor_et = (et.kind == RS_TY_VOID ||
                            rs_type_is_unresolved(et.kind) ||
                            layout(l, et).size == 0)
                               ? scalar(RS_TY_I64)
                               : et;
            Value v = typed_expr(l, list->items[0], stor_et);
            if (v.type.kind == RS_TY_VOID && stor_et.kind != RS_TY_VOID)
                v = value(stor_et, num(0));
            {
                Wire used = load(scalar(RS_TY_I64), handle, 8);
                unsigned fresh = label();
                branch(OP_BRNZ, cmp(CC_NE, used, num(0)), fresh);
                vec_init_field(l, handle, stor_et, num(0));
                unsigned esz0 = layout(l, stor_et).size;
                store(scalar(RS_TY_I64), handle, 8, num(esz0));
                mark(fresh);
            }
            vec_push_field(l, handle, stor_et, v);
            if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                (size_t)rt.id < l->mod->enum_count) {
                const RsEnumDef *ed = &l->mod->enums[rt.id];
                int ok_v = rs_find_enum_variant(ed, "Ok", 2);
                Wire dest = frame(l, rt);
                tag_store(l, dest, rt, num(ok_v < 0 ? 0 : ok_v));
                return value(rt, dest);
            }
            return unit();
        }
        /* recv: pop the front of the queue, Err when empty (a blocking recv
         * on an empty queue would deadlock this single-threaded model). */
        if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *ed = &l->mod->enums[rt.id];
            int ok_v = rs_find_enum_variant(ed, "Ok", 2);
            int err_v = rs_find_enum_variant(ed, "Err", 3);
            if (err_v < 0) err_v = 1;
            if (ok_v < 0) ok_v = 0;
            {
                Wire len0 = vec_len_field(l, handle);
                unsigned nonempty9 = label();
                branch(OP_BRNZ, cmp(CC_NE, len0, num(0)), nonempty9);
                for (unsigned ps9 = 0; ps9 < l->pending_spawn_count; ps9++) {
                    Value hv9 = value(l->pending_spawn_types[ps9],
                                      l->pending_spawn_wires[ps9]);
                    emit_thread_replay(l, hv9,
                                       l->pending_spawn_rets[ps9]);
                }
                mark(nonempty9);
            }
            Wire dest = frame(l, rt);
            copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
            Wire len = vec_len_field(l, handle);
            unsigned empty = label(), done = label();
            branch(OP_BRNZ, cmp(CC_EQ, len, num(0)), empty);
            tag_store(l, dest, rt, num(ok_v));
            {
                Type pt = variant_type(&ed->variants[ok_v]);
                if ((rs_type_is_unresolved(et.kind) ||
                     (et.kind == RS_TY_I64 && et.id < 0)) &&
                    !rs_type_is_unresolved(pt.kind) && pt.kind != RS_TY_VOID)
                    et = pt;
                /* Zero-sized payloads were stored in synthetic i64
                 * slots by send (see above). */
                Type fet = (et.kind == RS_TY_VOID ||
                            rs_type_is_unresolved(et.kind) ||
                            layout(l, et).size == 0)
                               ? scalar(RS_TY_I64)
                               : et;
                Wire out = frame(l, fet);
                unsigned esz0 = layout(l, fet).size;
                Wire used = load(scalar(RS_TY_I64), handle, 8);
                Wire esz = mux(cmp(CC_NE, used, num(0)), used, num(esz0));
                Wire rargs[5] = { handle, esz, num(0), out, num(0) };
                (void)vec_cfrt_call(l, "cf_vec_remove", scalar(RS_TY_I32), rargs, 5);
                Value pv = fetch(l, fet, out, 0);
                put(l, dest, layout(l, rt).offsets[0], convert(l, pt, pv));
            }
            jump(done);
            mark(empty);
            tag_store(l, dest, rt, num(err_v));
            mark(done);
            return value(rt, dest);
        }
        return default_value(l, rt);
    }
    if (a.type.kind == RS_TY_BOOL && list->count == 1 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "then")) {
        int fid = find_fn_idx(l->mod, list->items[0]);
        Type rt = expr_type(e);
        if (fid >= 0 && rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int some_v = rs_find_enum_variant(red, "Some", 4);
            int none_v = rs_find_enum_variant(red, "None", 4);
            if (some_v >= 0 && none_v >= 0) {
                const RsFn *cf = &l->mod->fns[fid];
                Type cty = type(cf->ret_type, cf->ret_struct_id);
                Wire dest = frame(l, rt);
                copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
                tag_store(l, dest, rt, num(none_v));
                unsigned end = label();
                branch(OP_BRNZ, a.w, end);
                Value inner = call_fn_value(l, fid, cty, NULL, 0);
                tag_store(l, dest, rt, num(some_v));
                Type pt = variant_type(&red->variants[some_v]);
                put(l, dest, layout(l, rt).offsets[0], convert(l, pt, inner));
                mark(end);
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return value(rt, dest);
            }
        }
        return default_value(l, rt);
    }
    if (!list->count &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "clone") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "to_owned"))) {
        Type base = a.type;
        if (base.kind == RS_TY_PTR && base.id >= 0 &&
            (size_t)base.id < l->mod->ptr_count &&
            l->mod->ptrs[base.id].elem_type == RS_TY_STRUCT &&
            l->mod->ptrs[base.id].elem_struct_id >= 0)
            base = type(RS_TY_STRUCT, l->mod->ptrs[base.id].elem_struct_id);
        if (base.kind == RS_TY_STRUCT && base.id >= 0 &&
            (size_t)base.id < l->mod->struct_count) {
            const RsStructDef *wsd = &l->mod->structs[base.id];
            bool wrapper =
                lower_container_name_starts(wsd->name, wsd->name_len, "Box") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "Arc") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "Rc");
            if (wrapper && wsd->template_arg_count >= 1 &&
                wsd->template_args[0] == RS_TY_SLICE &&
                wsd->template_arg_sids[0] >= 0 &&
                (size_t)wsd->template_arg_sids[0] < l->mod->slice_count) {
                Type rt = expr_type(e);
                const RsSliceDef *sl = &l->mod->slices[wsd->template_arg_sids[0]];
                Type et = type(sl->elem_type, sl->elem_struct_id);
                unsigned esz = layout(l, et).size;
                if (!esz) esz = 1;
                Wire pair = load(scalar(RS_TY_PTR), a.w, 0);
                Wire cargs[2] = { pair, num(esz) };
                Wire newpair = vec_cfrt_call(l, "cf_box_clone_slice",
                                             scalar(RS_TY_PTR), cargs, 2);
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Wire dest = frame(l, rt);
                store(scalar(RS_TY_PTR), dest, 0, newpair);
                return value(rt, dest);
            }
        }
    }
    /* &String has a slice view (for comparisons), but its methods
     * are String methods, not slice methods: keep them on the
     * String handling below (clone/to_string/len/...). */
    bool str_pointee9 = false;
    if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->ptr_count &&
        l->mod->ptrs[a.type.id].elem_type == RS_TY_STRUCT &&
        l->mod->ptrs[a.type.id].elem_struct_id >= 0 &&
        (size_t)l->mod->ptrs[a.type.id].elem_struct_id < l->mod->struct_count) {
        const RsStructDef *psd9 =
            &l->mod->structs[l->mod->ptrs[a.type.id].elem_struct_id];
        str_pointee9 = lower_container_name_starts(psd9->name, psd9->name_len,
                                                   "String");
    }
    /* Compiler-internal __cf_ desugars (__cf_lock_value, __cf_deref,
     * thread-local helpers) have dedicated branches below; never route
     * them through slice_method (which would default them). */
    bool cf_internal9 = RS_STR_PREFIX(e->u.method_call.name, e->u.method_call.name_len, "__cf_");
    if (!cf_internal9 && !str_pointee9 && (a.type.kind == RS_TY_PTR ||
        (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
         (size_t)a.type.id < l->mod->struct_count &&
         (lower_container_name_starts(l->mod->structs[a.type.id].name,
                                      l->mod->structs[a.type.id].name_len, "Box") ||
          lower_container_name_starts(l->mod->structs[a.type.id].name,
                                      l->mod->structs[a.type.id].name_len, "Arc") ||
          lower_container_name_starts(l->mod->structs[a.type.id].name,
                                      l->mod->structs[a.type.id].name_len, "Rc"))))) {
        Type vst, vet;
        Wire vd, vl;
        if (lower_slice_view(l, a, &vst, &vd, &vl, &vet) &&
            vst.kind == RS_TY_SLICE && vst.id >= 0 &&
            (size_t)vst.id < l->mod->slice_count) {
            Type et_expr = expr_type(e);
            if (et_expr.kind == RS_TY_SLICE && et_expr.id >= 0 &&
                (size_t)et_expr.id < l->mod->slice_count)
                vst = et_expr;
            /* `.cast::<U>()` on a pointer to a slice keeps only the data
             * pointer, which is already the first word of the value. It must
             * not go through slice_method, which would treat the pointer as
             * a slice of its own. */
            if (!list->count && et_expr.kind == RS_TY_PTR &&
                (named(e->u.method_call.name, e->u.method_call.name_len, "cast") ||
                 named(e->u.method_call.name, e->u.method_call.name_len, "cast_mut") ||
                 named(e->u.method_call.name, e->u.method_call.name_len, "cast_const")))
                return value(et_expr, a.w);
            /* Pointer arithmetic on a pointer to an array strides whole
             * arrays; it is not a slice method. */
            {
                const char *mn2 = e->u.method_call.name;
                size_t ml2 = e->u.method_call.name_len;
                bool ptr_arith2 =
                    ((RS_STR_EQ(mn2, ml2, "add") ||
                                  RS_STR_EQ(mn2, ml2, "sub"))) ||
                    (RS_STR_EQ(mn2, ml2, "addr")) ||
                    (RS_STR_EQ(mn2, ml2, "offset")) ||
                    (RS_STR_EQ(mn2, ml2, "is_null")) ||
                    ((RS_STR_EQ(mn2, ml2, "byte_add") ||
                                  RS_STR_EQ(mn2, ml2, "byte_sub"))) ||
                    (RS_STR_EQ(mn2, ml2, "is_aligned")) ||
                    ((RS_STR_EQ(mn2, ml2, "wrapping_add") ||
                                   RS_STR_EQ(mn2, ml2, "wrapping_sub") ||
                                   RS_STR_EQ(mn2, ml2, "align_offset"))) ||
                    RS_STR_EQ(mn2, ml2, "wrapping_offset") ||
                    RS_STR_EQ(mn2, ml2, "expose_provenance");
                if (ptr_arith2 &&
                    a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
                    (size_t)a.type.id < l->mod->ptr_count) {
                    /* fall through to the raw-pointer method handling */
                } else {
                    if (list->count > MAX_CALL_ARGS)
                        cf_micro_diag_error_at(e->span.line, e->span.col,
                                               "invalid builtin method");
                    Value vargs[MAX_CALL_ARGS];
                    for (size_t i = 0; i < list->count; i++)
                        vargs[i] = expression(l, list->items[i]);
                    return slice_method(l, e, (Value){vst, vd, vl}, vargs);
                }
            }
        }
    }
    if (!list->count && a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count) {
        const RsStructDef *nsd = &l->mod->structs[a.type.id];
        if (nsd->name_len >= 7 &&
            memmem(nsd->name, nsd->name_len, "NonNull", 7) &&
            (named(e->u.method_call.name, e->u.method_call.name_len, "as_ptr") ||
             named(e->u.method_call.name, e->u.method_call.name_len, "as_mut_ptr"))) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            return value(expr_type(e), a.w);
        }
    }
    if (!list->count && a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count) {
        const RsStructDef *lsd = &l->mod->structs[a.type.id];
        if (lsd->name_len >= 6 &&
            memcmp(lsd->name + (lsd->name_len >= 6 ? lsd->name_len - 6 : 0),
                   "Layout", 6) == 0 &&
            (named(e->u.method_call.name, e->u.method_call.name_len, "size") ||
             named(e->u.method_call.name, e->u.method_call.name_len, "align"))) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            return default_value(l, expr_type(e));
        }
    }
    if (!list->count && a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        ((named(e->u.method_call.name, e->u.method_call.name_len, "start")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "end")))) {
        const RsStructDef *rsd = &l->mod->structs[a.type.id];
        if (lower_container_name_starts(rsd->name, rsd->name_len, "Range") ||
            lower_container_name_starts(rsd->name, rsd->name_len, "RangeInclusive")) {
            const char *fn = e->u.method_call.name;
            size_t fl = e->u.method_call.name_len;
            for (size_t fi = 0; fi < rsd->field_count; fi++) {
                if (rs_slice_eq(rsd->fields[fi].name, rsd->fields[fi].name_len, fn, fl)) {
                    RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                    return value(expr_type(e),
                                 offset(a.w, (int)layout(l, a.type).offsets[fi]));
                }
            }
        }
    }
    if (!list->count &&
        named(e->u.method_call.name, e->u.method_call.name_len, "transpose") &&
        expr_type(e).kind == RS_TY_ENUM) {
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
        return default_value(l, expr_type(e));
    }
    if (!list->count &&
        named(e->u.method_call.name, e->u.method_call.name_len, "layout_style")) {
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
        return default_value(l, expr_type(e));
    }
    if (a.type.kind == RS_TY_STRUCT && !list->count &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "get_mut") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "get_ref") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_mut") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_ref") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_pin_mut") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_pin_ref"))) {
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
        return a;
    }
    {
        Type it = {0};
        if (lower_instant_type(l, a.type, &it)) {
            const char *inm = e->u.method_call.name;
            size_t inl = e->u.method_call.name_len;
            RS_SHIM(RS_SHIM_LOWER_STD_DURATION, e->span);
            int dsid = rs_find_struct(l->mod, "Duration", 8);
            if (dsid >= 0) {
                Type dur_t = type(RS_TY_STRUCT, dsid);
                if (!list->count &&
                    (RS_STR_EQ(inm, inl, "elapsed"))) {
                    Value now = lower_instant_now(l, it);
                    Wire diff = lower_instant_diff_ns(l, it, now, a, NULL);
                    return lower_instant_from_total_ns(l, dur_t, diff);
                }
                if (list->count == 1 &&
                    (RS_STR_EQ(inm, inl, "duration_since") ||
                     RS_STR_EQ(inm, inl, "saturating_duration_since") ||
                     RS_STR_EQ(inm, inl, "checked_duration_since"))) {
                    Value other = expression(l, list->items[0]);
                    Wire lt = WIRE_NONE;
                    Wire diff = lower_instant_diff_ns(l, it, a, other, &lt);
                    Value dv = lower_instant_from_total_ns(l, dur_t, diff);
                    if (RS_STR_EQ(inm, inl, "checked_duration_since")) {
                        Type rt = expr_type(e);
                        Binding res = temporary(l, rt);
                        unsigned none = label(), done = label();
                        branch(OP_BRNZ, lt, none);
                        set(l, res, iter_option(l, rt.id, true, dv));
                        jump(done);
                        mark(none);
                        set(l, res, iter_option(l, rt.id, false, unit()));
                        mark(done);
                        return get(l, res);
                    }
                    return dv;
                }
                if (list->count == 1 &&
                    (RS_STR_EQ(inm, inl, "checked_add") ||
                     RS_STR_EQ(inm, inl, "checked_sub"))) {
                    Value other = expression(l, list->items[0]);
                    Type dur_t = other.type;
                    if (dur_t.kind != RS_TY_STRUCT && dur_t.kind != RS_TY_PTR)
                        dur_t = type(RS_TY_STRUCT, dsid);
                    Wire base = lower_instant_total_ns(l, it, a.w);
                    Wire delta = lower_instant_total_ns(l, dur_t, other.w);
                    Wire out_total = base;
                    Wire bad = num(0);
                    if (RS_STR_EQ(inm, inl, "checked_sub")) {
                        bad = cmp(CC_LT, base, delta);
                        out_total = mux(bad, num(0), op2(OP_SUB, base, delta));
                    } else {
                        out_total = op2(OP_ADD, base, delta);
                        bad = cmp(CC_LT, out_total, base);
                    }
                    Value iv = lower_instant_from_total_ns(l, it, out_total);
                    Type rt = expr_type(e);
                    Binding res = temporary(l, rt);
                    unsigned none = label(), done = label();
                    branch(OP_BRNZ, bad, none);
                    set(l, res, iter_option(l, rt.id, true, iv));
                    jump(done);
                    mark(none);
                    set(l, res, iter_option(l, rt.id, false, unit()));
                    mark(done);
                    return get(l, res);
                }
            }
        }
    }
    {
        Type dt = {0};
        if (lower_duration_type(l, a.type, &dt)) {
            const char *dn = e->u.method_call.name;
            size_t dnl = e->u.method_call.name_len;
            RS_SHIM(RS_SHIM_LOWER_STD_DURATION, e->span);
            if (!list->count && RS_STR_EQ(dn, dnl, "as_secs")) {
                Value sv = lower_duration_field(l, dt, a.w, 0);
                return sv;
            }
            if (!list->count && RS_STR_EQ(dn, dnl, "subsec_nanos")) {
                return lower_duration_field(l, dt, a.w, 1);
            }
            if (!list->count && RS_STR_EQ(dn, dnl, "is_zero")) {
                Value sv = lower_duration_field(l, dt, a.w, 0);
                Value nv = lower_duration_field(l, dt, a.w, 1);
                Wire z = op2(OP_AND, cmp(CC_EQ, sv.w, num(0)),
                             cmp(CC_EQ, nv.w, num(0)));
                return value(scalar(RS_TY_BOOL), z);
            }
            if (!list->count && rs_is_duration_total_method(dn, dnl)) {
                Value sv = lower_duration_field(l, dt, a.w, 0);
                Value nv = lower_duration_field(l, dt, a.w, 1);
                Wire n64 = convert(l, scalar(RS_TY_U64), nv).w;
                Wire total;
                if (RS_STR_EQ(dn, dnl, "as_nanos")) {
                    total = op2(OP_ADD,
                                op2(OP_MUL, sv.w, num(1000000000)),
                                n64);
                } else if (RS_STR_EQ(dn, dnl, "as_millis")) {
                    total = op2(OP_ADD,
                                op2(OP_MUL, sv.w, num(1000)),
                                op2(OP_UDIV, n64, num(1000000)));
                } else {
                    total = op2(OP_ADD,
                                op2(OP_MUL, sv.w, num(1000000)),
                                op2(OP_UDIV, n64, num(1000)));
                }
                return convert(l, scalar(RS_TY_U128),
                               value(scalar(RS_TY_U64), total));
            }
            if (list->count == 1 && rs_is_duration_arith_method(dn, dnl)) {
                Value other = expression(l, list->items[0]);
                Type ot = {0};
                if (!lower_duration_type(l, other.type, &ot))
                    other = default_value(l, dt);
                Value s1 = lower_duration_field(l, dt, a.w, 0);
                Value n1 = lower_duration_field(l, dt, a.w, 1);
                Value s2 = lower_duration_field(l, ot, other.w, 0);
                Value n2 = lower_duration_field(l, ot, other.w, 1);
                Wire n2w = convert(l, scalar(RS_TY_U32), n2).w;
                bool is_add = RS_STR_SUFFIX(dn, dnl, "add");
                bool sat = RS_STR_PREFIX(dn, dnl, "saturating_");
                Type rt = expr_type(e);
                Wire secs, nanos;
                Wire ok = num(1);
                if (is_add) {
                    Wire ns = op2(OP_ADD, n1.w, n2w);
                    Wire carry = cmp(CC_GE, ns, num(1000000000));
                    Wire nrem = mux(carry, op2(OP_SUB, ns, num(1000000000)), ns);
                    Wire s0 = op2(OP_ADD, s1.w, s2.w);
                    Wire ov1 = cmp(CC_LT, s0, s1.w);
                    Wire s1c = op2(OP_ADD, s0, num(1));
                    Wire ov2 = cmp(CC_LT, s1c, s0);
                    secs = mux(carry, s1c, s0);
                    Wire ov = op2(OP_OR, ov1, mux(carry, ov2, num(0)));
                    ok = cmp(CC_EQ, ov, num(0));
                    nanos = convert(l, scalar(RS_TY_U32),
                                    value(scalar(RS_TY_U64), nrem)).w;
                } else {
                    Wire borrow = cmp(CC_LT, n1.w, n2w);
                    Wire nsub = op2(OP_SUB, n1.w, n2w);
                    Wire nbor = op2(OP_ADD, op2(OP_SUB, n1.w, n2w),
                                    num(1000000000));
                    nanos = convert(l, scalar(RS_TY_U32),
                                    value(scalar(RS_TY_U64),
                                          mux(borrow, nbor, nsub))).w;
                    Wire s0 = op2(OP_SUB, s1.w, s2.w);
                    Wire s0b = op2(OP_SUB, s0, num(1));
                    secs = mux(borrow, s0b, s0);
                    Wire under = cmp(CC_LT, s1.w, s2.w);
                    Wire equal_s = cmp(CC_EQ, s1.w, s2.w);
                    Wire under_n = op2(OP_AND, equal_s,
                                       cmp(CC_LT, n1.w, n2w));
                    Wire bad = op2(OP_OR, under, under_n);
                    ok = cmp(CC_EQ, bad, num(0));
                }
                if (sat) {
                    secs = mux(ok, secs, is_add ? num((int64_t)UINT64_MAX) : num(0));
                    nanos = mux(ok, nanos, is_add ? num(999999999) : num(0));
                    Value dv = lower_duration_make(l, rt, secs, nanos);
                    return dv;
                }
                if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                    (size_t)rt.id < l->mod->enum_count) {
                    const RsEnumDef *red = &l->mod->enums[rt.id];
                    int some = rs_find_enum_variant(red, "Some", 4);
                    int none = rs_find_enum_variant(red, "None", 4);
                    Wire dest = frame(l, rt);
                    copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
                    unsigned is_some = label(), done = label();
                    branch(OP_BRNZ, ok, is_some);
                    tag_store(l, dest, rt, num(none));
                    jump(done);
                    mark(is_some);
                    tag_store(l, dest, rt, num(some));
                    Value dv = lower_duration_make(l, dt, secs, nanos);
                    if (some >= 0 && red->variants[some].has_payload) {
                        Type pt = variant_type(&red->variants[some]);
                        put(l, dest, (int)layout(l, rt).offsets[0],
                            convert(l, pt, dv));
                    }
                    mark(done);
                    return value(rt, dest);
                }
                return lower_duration_make(l, dt, secs, nanos);
            }
        }
    }
    if (named(e->u.method_call.name, e->u.method_call.name_len,
              "__cf_lock_value")) {
        Value r = expression(l, e->u.method_call.receiver);
        Type rt = expr_type(e);
        if ((rt.kind == RS_TY_STRUCT || rt.kind == RS_TY_ENUM) &&
            (r.type.kind == RS_TY_STRUCT || r.type.kind == RS_TY_ENUM) &&
            (rt.kind != r.type.kind || rt.id != r.type.id)) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            return default_value(l, rt);
        }
        return convert(l, rt, r);
    }
    if (e->u.method_call.receiver &&
        e->u.method_call.receiver->kind == RS_EXPR_METHOD_CALL &&
        RS_STR_EQ(e->u.method_call.receiver->u.method_call.name, e->u.method_call.receiver->u.method_call.name_len, "__cf_lock_value") &&
        ((named(e->u.method_call.name, e->u.method_call.name_len, "unwrap")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "expect")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "unwrap_or")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "unwrap_or_else")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "unwrap_or_default")))) {
        Value r = expression(l, e->u.method_call.receiver);
        return convert(l, expr_type(e), r);
    }
    if (named(e->u.method_call.name, e->u.method_call.name_len,
              "__cf_deref")) {
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
        return default_value(l, expr_type(e));
    }
    if (named(e->u.method_call.name, e->u.method_call.name_len,
              "__cf_thread_local_try_with") ||
        named(e->u.method_call.name, e->u.method_call.name_len,
              "__cf_thread_local_with")) {
        bool is_try = e->u.method_call.name[18] == 't';
        int fid = list->count == 1 ? find_fn_idx(l->mod, list->items[0]) : -1;
        Type rt = expr_type(e);
        Type c_ret = rt;
        if (is_try && rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int okv = rs_find_enum_variant(red, "Ok", 2);
            if (okv >= 0 && red->variants[okv].has_payload)
                c_ret = variant_type(&red->variants[okv]);
        }
        Value cv = unit();
        if (fid >= 0) {
            Wire argv[2];
            unsigned n = 0;
            argv[n++] = a.w;
            if (pair(a.type)) argv[n++] = a.hi;
            cv = call_fn_value(l, fid, c_ret, argv, n);
        } else {
            cv = default_value(l, c_ret);
        }
        RS_SHIM(RS_SHIM_LOWER_THREAD_LOCAL_METHODS, e->span);
        if (!is_try) return cv;
        if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int okv = rs_find_enum_variant(red, "Ok", 2);
            Wire dest = frame(l, rt);
            copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
            tag_store(l, dest, rt, num(okv));
            if (okv >= 0 && red->variants[okv].has_payload) {
                Type pt = variant_type(&red->variants[okv]);
                put(l, dest, (int)layout(l, rt).offsets[0],
                    convert(l, pt, cv));
            }
            return value(rt, dest);
        }
        return cv;
    }
    if (named(e->u.method_call.name, e->u.method_call.name_len,
              "get_or_insert_with") && list->count == 1 &&
        a.type.kind == RS_TY_ENUM && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->enum_count) {
        const RsEnumDef *oed = &l->mod->enums[a.type.id];
        if (lower_container_name_starts(oed->name, oed->name_len, "Option")) {
            int some_v = rs_find_enum_variant(oed, "Some", 4);
            Layout ol = layout(l, a.type);
            Wire dest = a.w;
            if (some_v >= 0) {
                Wire is_some = cmp(CC_EQ, tag(l, a), num(some_v));
                unsigned have = label(), make_some = label(), done = label();
                branch(OP_BRNZ, is_some, have);
                mark(make_some);
                tag_store(l, dest, a.type, num(some_v));
                if (oed->variants[some_v].has_payload) {
                    Type pt = variant_type(&oed->variants[some_v]);
                    int fid = find_fn_idx(l->mod, list->items[0]);
                    Value arg;
                    if (fid >= 0)
                        arg = call_fn_value(l, fid, pt, NULL, 0);
                    else
                        arg = expression(l, list->items[0]);
                    put(l, dest, (int)ol.offsets[0], convert(l, pt, arg));
                }
                jump(done);
                mark(have);
                mark(done);
            }
            RS_SHIM(RS_SHIM_LOWER_THREAD_LOCAL_METHODS, e->span);
            Type rt = expr_type(e);
            if (rt.kind == RS_TY_PTR)
                return value(rt, offset(dest, ol.offsets[0]));
            Type pt = (some_v >= 0 && oed->variants[some_v].has_payload)
                          ? variant_type(&oed->variants[some_v])
                          : scalar(RS_TY_U8);
            return fetch(l, pt, dest, (int)ol.offsets[0]);
        }
    }
    if (!list->count && RS_STR_EQ(e->u.method_call.name, e->u.method_call.name_len, "upgrade") &&
        ((a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
          (size_t)a.type.id < l->mod->struct_count &&
          lower_container_name_starts(l->mod->structs[a.type.id].name,
                                      l->mod->structs[a.type.id].name_len, "Weak")) ||
         a.type.kind == RS_TY_ENUM)) {
        Type rt = expr_type(e);
        if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
            (size_t)a.type.id < l->mod->struct_count &&
            rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsStructDef *wsd = &l->mod->structs[a.type.id];
            Type inner = lower_shared_inner_type(wsd);
            unsigned meta = lower_shared_meta_off(l, inner);
            Wire handle = load(scalar(RS_TY_PTR), a.w, 0);
            Wire strong = load(scalar(RS_TY_I64), offset(handle, (int)meta), 0);
            const RsEnumDef *oed = &l->mod->enums[rt.id];
            int sv = rs_find_enum_variant(oed, "Some", 4);
            int nv = rs_find_enum_variant(oed, "None", 4);
            if (sv < 0) sv = 0;
            if (nv < 0) nv = 1;
            Wire dest = frame(l, rt);
            copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
            Layout rl = layout(l, rt);
            unsigned some_l = label(), done = label();
            branch(OP_BRNZ, cmp(CC_NE, strong, num(0)), some_l);
            tag_store(l, dest, rt, num(nv));
            jump(done);
            mark(some_l);
            {
                store(scalar(RS_TY_I64), offset(handle, (int)meta), 0,
                      op2(OP_ADD, strong, num(1)));
                Type pt = variant_type(&oed->variants[sv]);
                Wire rframe = frame(l, pt);
                store(scalar(RS_TY_PTR), rframe, 0, handle);
                tag_store(l, dest, rt, num(sv));
                put(l, dest, (int)rl.offsets[0], value(pt, rframe));
            }
            mark(done);
            return value(rt, dest);
        }
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
        return default_value(l, expr_type(e));
    }
    if (!list->count && RS_STR_EQ(e->u.method_call.name, e->u.method_call.name_len, "waker") &&
        ((a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
          (size_t)a.type.id < l->mod->struct_count &&
          lower_container_name_starts(l->mod->structs[a.type.id].name,
                                      l->mod->structs[a.type.id].name_len, "Context")) ||
         (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
          (size_t)a.type.id < l->mod->ptr_count &&
          l->mod->ptrs[a.type.id].elem_type == RS_TY_STRUCT &&
          l->mod->ptrs[a.type.id].elem_struct_id >= 0 &&
          (size_t)l->mod->ptrs[a.type.id].elem_struct_id < l->mod->struct_count &&
          lower_container_name_starts(
              l->mod->structs[l->mod->ptrs[a.type.id].elem_struct_id].name,
              l->mod->structs[l->mod->ptrs[a.type.id].elem_struct_id].name_len,
              "Context")))) {
        Type rt = expr_type(e);
        if (record(l, rt)) {
            Wire d = frame(l, rt);
            copy_bytes(d, WIRE_NONE, layout(l, rt).size);
            return value(rt, d);
        }
        return value(rt, num(0));
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count && !list->count &&
        ((RS_STR_EQ(e->u.method_call.name, e->u.method_call.name_len, "start_bound")) ||
         (RS_STR_EQ(e->u.method_call.name, e->u.method_call.name_len, "end_bound")))) {
        const RsStructDef *bsd = &l->mod->structs[a.type.id];
        Type bt = expr_type(e);
        if (bsd->iter_def > 0 &&
            (size_t)(bsd->iter_def - 1) < l->mod->iter_count &&
            l->mod->iters[bsd->iter_def - 1].kind == RS_ITER_RANGE &&
            bt.kind == RS_TY_ENUM && bt.id >= 0 &&
            (size_t)bt.id < l->mod->enum_count) {
            const RsIterDef *idef = &l->mod->iters[bsd->iter_def - 1];
            bool is_start = e->u.method_call.name[0] == 's';
            Type it = type(idef->item_type, idef->item_sid);
            Value bv = iter_load_value(l, a.w,
                                       is_start ? ITER_OFF_STATE : ITER_OFF_SECOND,
                                       it);
            const RsEnumDef *bed = &l->mod->enums[bt.id];
            int vid = rs_find_enum_variant(bed, is_start ? "Included" : "Excluded", 8);
            if (vid < 0) vid = 0;
            Wire dest = frame(l, bt);
            tag_store(l, dest, bt, num(vid));
            if (bed->variants[vid].has_payload) {
                Type pt = variant_type(&bed->variants[vid]);
                put(l, dest, layout(l, bt).offsets[0], convert(l, pt, bv));
            }
            return value(bt, dest);
        }
        return default_value(l, bt);
    }
    if (list->count == 1 && list->items[0] &&
        list->items[0]->kind == RS_EXPR_DEFAULT &&
        named(e->u.method_call.name, e->u.method_call.name_len, "filter_map"))
        return a;
    if (named(e->u.method_call.name, e->u.method_call.name_len, "zip") &&
        list->count == 1 && e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
        (size_t)e->struct_id < l->mod->struct_count &&
        l->mod->structs[e->struct_id].iter_def > 0) {
        Value second = expression(l, list->items[0]);
        Type rt = expr_type(e);
        int did = l->mod->structs[e->struct_id].iter_def - 1;
        const RsIterDef *zdef = &l->mod->iters[did];
        Value f1 = a;
        if (zdef->base1 >= 0 &&
            (f1.type.kind == RS_TY_SLICE ||
             f1.type.kind == RS_TY_ARRAY)) {
            Value sv = f1;
            if (sv.type.kind == RS_TY_ARRAY) {
                Type st, et;
                Wire vd, vl;
                if (lower_slice_view(l, sv, &st, &vd, &vl, &et))
                    sv = (Value){st, vd, vl};
            }
            f1 = iter_slice_from_def(l, sv, zdef->base1);
        }
        Value f2 = second;
        if (zdef->base2 >= 0 &&
            (f2.type.kind == RS_TY_SLICE ||
             f2.type.kind == RS_TY_ARRAY)) {
            Value sv = f2;
            if (sv.type.kind == RS_TY_ARRAY) {
                Type st, et;
                Wire vd, vl;
                if (lower_slice_view(l, sv, &st, &vd, &vl, &et))
                    sv = (Value){st, vd, vl};
            }
            f2 = iter_slice_from_def(l, sv, zdef->base2);
        }
        Wire dest = frame(l, rt);
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
              num((uint64_t)did + 1));
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, f1.w);
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_SECOND), 0, f2.w);
        Wire l1 = load(scalar(RS_TY_USIZE), offset(f1.w, ITER_OFF_LEN), 0);
        Wire l2 = load(scalar(RS_TY_USIZE), offset(f2.w, ITER_OFF_LEN), 0);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0,
              mux(cmp(CC_LT, l1, l2), l1, l2));
        return value(rt, dest);
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count && !list->count &&
        RS_STR_EQ(e->u.method_call.name, e->u.method_call.name_len, "next")) {
        const RsStructDef *rsd = &l->mod->structs[a.type.id];
        if (RS_STR_PREFIX(rsd->name, rsd->name_len, "Range") &&
            (rsd->name_len == 5 || rsd->name[5] == '_' ||
             (RS_STR_PREFIX(rsd->name, rsd->name_len, "RangeInclusive"))) &&
            rsd->template_arg_count >= 1) {
            Type ety = type(rsd->template_args[0], rsd->template_arg_sids[0]);
            Layout rl = layout(l, a.type);
            Value start = fetch(l, ety, a.w, (int)rl.offsets[0]);
            Value end = fetch(l, ety, a.w, (int)rl.offsets[1]);
            Type ret = expr_type(e);
            if (ret.kind != RS_TY_ENUM || ret.id < 0 ||
                (size_t)ret.id >= l->mod->enum_count)
                return default_value(l, ret);
            const RsEnumDef *ed = &l->mod->enums[ret.id];
            int none_v = rs_find_enum_variant(ed, "None", 4);
            int some_v = rs_find_enum_variant(ed, "Some", 4);
            bool incl = RS_STR_PREFIX(rsd->name, rsd->name_len, "RangeInclusive");
            Wire dest = frame(l, ret);
            tag_store(l, dest, ret, num(none_v));
            unsigned done = label(), take = label();
            if (incl && rsd->field_count >= 3) {
                Value ex = fetch(l, scalar(RS_TY_BOOL), a.w, (int)rl.offsets[2]);
                branch(OP_BRNZ, ex.w, done);
                branch(OP_BRZ, cmp(CC_LE, start.w, end.w), done);
                jump(take);
                unsigned empty = label();
                mark(done);
                /* mark exhausted and return None */
                put(l, a.w, (int)rl.offsets[2], value(scalar(RS_TY_BOOL), num(1)));
                jump(empty);
                mark(take);
                tag_store(l, dest, ret, num(some_v));
                put(l, dest, layout(l, ret).offsets[0], start);
                unsigned not_last = label();
                branch(OP_BRNZ, cmp(CC_NE, start.w, end.w), not_last);
                put(l, a.w, (int)rl.offsets[2], value(scalar(RS_TY_BOOL), num(1)));
                jump(empty);
                mark(not_last);
                Value next = binary(l, RS_BIN_ADD, start,
                                    convert(l, ety, value(scalar(RS_TY_USIZE), num(1))));
                put(l, a.w, (int)rl.offsets[0], next);
                mark(empty);
                return value(ret, dest);
            }
            branch(OP_BRNZ, cmp(CC_GE, start.w, end.w), done);
            tag_store(l, dest, ret, num(some_v));
            put(l, dest, layout(l, ret).offsets[0], start);
            Value next = binary(l, RS_BIN_ADD, start,
                                convert(l, ety, value(scalar(RS_TY_USIZE), num(1))));
            put(l, a.w, (int)rl.offsets[0], next);
            mark(done);
            return value(ret, dest);
        }
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count && !list->count &&
        ((RS_STR_EQ(e->u.method_call.name, e->u.method_call.name_len, "next")) ||
         (RS_STR_EQ(e->u.method_call.name, e->u.method_call.name_len, "next_back")))) {
        const RsStructDef *osd = &l->mod->structs[a.type.id];
        if (osd->template_arg_count >= 2 &&
            (lower_container_name_starts(osd->name, osd->name_len, "Drain") ||
             lower_container_name_starts(osd->name, osd->name_len, "IntoIter") ||
             lower_container_name_starts(osd->name, osd->name_len, "Iter") ||
             lower_container_name_starts(osd->name, osd->name_len, "IterMut") ||
             lower_container_name_starts(osd->name, osd->name_len, "Keys") ||
             lower_container_name_starts(osd->name, osd->name_len, "Values") ||
             lower_container_name_starts(osd->name, osd->name_len, "ValuesMut")))
            return default_value(l, expr_type(e));
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        (!list->count ||
         (list->count == 1 && RS_STR_EQ(e->u.method_call.name, e->u.method_call.name_len, "insert")))) {
        const char *om = e->u.method_call.name;
        size_t oml = e->u.method_call.name_len;
        bool oe_get = (RS_STR_EQ(om, oml, "get")) ||
                      (RS_STR_EQ(om, oml, "get_mut")) ||
                      (RS_STR_EQ(om, oml, "into_mut"));
        bool oe_remove_entry = RS_STR_EQ(om, oml, "remove_entry");
        bool oe_remove = RS_STR_EQ(om, oml, "remove");
        bool oe_key = RS_STR_EQ(om, oml, "key");
        bool ve_insert = RS_STR_EQ(om, oml, "insert") &&
                         list->count == 1;
        if (ve_insert) {
            const RsStructDef *osd = &l->mod->structs[a.type.id];
            if (osd->template_arg_count >= 2 &&
                lower_container_name_starts(osd->name, osd->name_len,
                                            "VacantEntry")) {
                Type vt = type(osd->template_args[1], osd->template_arg_sids[1]);
                Type pt = expr_type(e);
                Wire buf = frame(l, vt);
                copy_bytes(buf, WIRE_NONE, layout(l, vt).size);
                return value(pt, buf);
            }
        }
        if (oe_get || oe_remove_entry || oe_remove || oe_key) {
            const RsStructDef *osd = &l->mod->structs[a.type.id];
            if (osd->template_arg_count >= 2 &&
                lower_container_name_starts(osd->name, osd->name_len,
                                            "OccupiedEntry")) {
                Type kt = type(osd->template_args[0], osd->template_arg_sids[0]);
                Type vt = type(osd->template_args[1], osd->template_arg_sids[1]);
                Type pt = expr_type(e);
                if (oe_get) {
                    Wire buf = frame(l, vt);
                    copy_bytes(buf, WIRE_NONE, layout(l, vt).size);
                    return value(pt, buf);
                }
                if (oe_remove_entry) {
                    Wire dest = frame(l, pt);
                    copy_bytes(dest, WIRE_NONE, layout(l, pt).size);
                    return value(pt, dest);
                }
                if (oe_key) {
                    Wire buf = frame(l, kt);
                    copy_bytes(buf, WIRE_NONE, layout(l, kt).size);
                    return value(pt, buf);
                }
                if (record(l, pt)) {
                    Wire buf = frame(l, pt);
                    copy_bytes(buf, WIRE_NONE, layout(l, pt).size);
                    return value(pt, buf);
                }
                return value(pt, num(0));
            }
        }
        if (oe_key) {
            const RsStructDef *osd = &l->mod->structs[a.type.id];
            if (osd->template_arg_count >= 2 &&
                lower_container_name_starts(osd->name, osd->name_len,
                                            "VacantEntry")) {
                Type kt = type(osd->template_args[0], osd->template_arg_sids[0]);
                Type pt = expr_type(e);
                Wire buf = frame(l, kt);
                copy_bytes(buf, WIRE_NONE, layout(l, kt).size);
                return value(pt, buf);
            }
        }
    }
    if (a.type.kind == RS_TY_ARRAY && list->count == 1 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "get_unchecked") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "get_unchecked_mut"))) {
        Type et = element(l, a.type);
        Wire idx = expression(l, list->items[0]).w;
        return value(expr_type(e), indexed(l, a.w, et, idx));
    }
    if (a.type.kind == RS_TY_ARRAY && !list->count &&
        named(e->u.method_call.name, e->u.method_call.name_len, "len"))
        return value(scalar(RS_TY_USIZE), num((int64_t)a.type.len));
    if (a.type.kind == RS_TY_ARRAY && !list->count &&
        named(e->u.method_call.name, e->u.method_call.name_len, "is_empty"))
        return value(scalar(RS_TY_BOOL), num(a.type.len == 0));
    if (a.type.kind == RS_TY_ARRAY && list->count == 1 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "map")) {
        int fid = find_fn_idx(l->mod, list->items[0]);
        if (fid >= 0) {
            Type rt = expr_type(e);
            Type el = element(l, a.type);
            Type outel = element(l, rt);
            Wire dest = frame(l, rt);
            for (size_t i = 0; i < a.type.len; i++) {
                Value item = fetch(l, el, indexed(l, a.w, el, num((int64_t)i)), 0);
                Wire argv[MAX_CALL_ARGS];
                unsigned n = 0;
                argv[n++] = item.w;
                if (pair(el)) argv[n++] = item.hi;
                Value mapped = call_fn_value(l, fid, outel, argv, n);
                put(l, dest, (int)(i * layout(l, outel).size), mapped);
            }
            return value(rt, dest);
        }
    }
    if (a.type.kind == RS_TY_ARRAY && !list->count &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "iter") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "iter_mut") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "into_iter"))) {
        Type rt = expr_type(e);
        return (Value){rt, a.w, num((int64_t)a.type.len)};
    }
    if (a.type.kind == RS_TY_ARRAY && list->count == 1 &&
        e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
        (size_t)e->struct_id < l->mod->struct_count &&
        l->mod->structs[e->struct_id].iter_def > 0 &&
        l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
            RS_ITER_CHUNK) {
        return lower_chunk_iter_from(l, e, a.w,
                                     num((int64_t)a.type.len),
                                     list->items[0]);
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        lower_container_name_starts(l->mod->structs[a.type.id].name,
                                    l->mod->structs[a.type.id].name_len, "String") &&
        !list->count &&
        named(e->u.method_call.name, e->u.method_call.name_len, "bytes")) {
        /* String::bytes() iterates the underlying [u8] slice. */
        return convert(l, expr_type(e), a);
    }
    if (!list->count &&
        named(e->u.method_call.name, e->u.method_call.name_len, "chars") &&
        e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
        (size_t)e->struct_id < l->mod->struct_count &&
        l->mod->structs[e->struct_id].iter_def > 0 &&
        l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
            RS_ITER_CHARS) {
        return iter_chars(l, e, a);
    }
    if (a.type.kind == RS_TY_SLICE && list->count == 2 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "rfold")) {
        int fid = find_fn_idx(l->mod, list->items[1]);
        if (fid >= 0) {
            const RsFn *cf = &l->mod->fns[fid];
            Type rt = expr_type(e);
            size_t call_arity = cf->param_count >= cf->closure_cap_count
                                    ? cf->param_count - cf->closure_cap_count : 0;
            Type at = rt;
            Value init = expression(l, list->items[0]);
            if (init.type.kind == RS_TY_TUPLE && init.type.id >= 0 &&
                (size_t)init.type.id < l->mod->tuple_count) {
                at = init.type;
            }
            Binding acc = temporary(l, at);
            set(l, acc, convert(l, at, init));
            Binding idx = temporary(l, scalar(RS_TY_USIZE));
            set(l, idx, value(scalar(RS_TY_USIZE), a.hi));
            unsigned loop = label(), done = label();
            mark(loop);
            branch(OP_BRNZ, cmp(CC_EQ, get(l, idx).w, num(0)), done);
            set(l, idx, value(scalar(RS_TY_USIZE),
                              op2(OP_SUB, get(l, idx).w, num(1))));
            Wire i = get(l, idx).w;
            Wire argv[MAX_CALL_ARGS];
            unsigned n = 0;
            Value av = get(l, acc);
            if (av.type.kind == RS_TY_TUPLE && av.type.id >= 0 &&
                (size_t)av.type.id < l->mod->tuple_count) {
                const RsTupleDef *td = &l->mod->tuples[av.type.id];
                Layout r = layout(l, av.type);
                for (size_t k = 0; k < td->count && k + 1 < call_arity; k++) {
                    Type ft = tuple_elem_type(td, k);
                    Value fv = fetch(l, ft, av.w, (int)r.offsets[k]);
                    argv[n++] = fv.w;
                    if (pair(ft)) argv[n++] = fv.hi;
                }
            }
            Wire byte = load(scalar(RS_TY_U8), op2(OP_ADD, a.w, i), 0);
            Value chv = convert(l, scalar(RS_TY_U32), value(scalar(RS_TY_U8), byte));
            argv[n++] = chv.w;
            Value next = call_fn_value(l, fid, rt, argv, n);
            set(l, acc, next);
            jump(loop);
            mark(done);
            return get(l, acc);
        }
    }
    if (a.type.kind == RS_TY_SLICE && list->count == 1 &&
        e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
        (size_t)e->struct_id < l->mod->struct_count &&
        l->mod->structs[e->struct_id].iter_def > 0 &&
        l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
            RS_ITER_CHUNK) {
        return lower_chunk_iter_from(l, e, a.w,
                                     a.hi != WIRE_NONE ? a.hi : num(0),
                                     list->items[0]);
    }
    if (a.type.kind == RS_TY_SLICE && !list->count &&
        named(e->u.method_call.name, e->u.method_call.name_len, "utf8_chunks") &&
        e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
        (size_t)e->struct_id < l->mod->struct_count &&
        l->mod->structs[e->struct_id].iter_def > 0 &&
        l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
            RS_ITER_UTF8_CHUNKS) {
        return lower_utf8_chunks_from(l, e, a.w,
                                      a.hi != WIRE_NONE ? a.hi : num(0));
    }
    if (a.type.kind == RS_TY_SLICE && !list->count &&
        a.type.id >= 0 && (size_t)a.type.id < l->mod->slice_count &&
        l->mod->slices[a.type.id].is_str &&
        named(e->u.method_call.name, e->u.method_call.name_len, "char_indices"))
        return iter_char_indices(l, e, a);
    if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->ptr_count &&
        l->mod->ptrs[a.type.id].elem_type == RS_TY_STRUCT &&
        l->mod->ptrs[a.type.id].elem_struct_id >= 0 &&
        (size_t)l->mod->ptrs[a.type.id].elem_struct_id < l->mod->struct_count &&
        l->mod->structs[l->mod->ptrs[a.type.id].elem_struct_id].iter_def > 0) {
        a.type = type(RS_TY_STRUCT, l->mod->ptrs[a.type.id].elem_struct_id);
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        l->mod->structs[a.type.id].iter_def > 0 &&
        (size_t)(l->mod->structs[a.type.id].iter_def - 1) < l->mod->iter_count &&
        l->mod->iters[l->mod->structs[a.type.id].iter_def - 1].kind == RS_ITER_RANGE &&
        list->count == 1 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "contains")) {
        const RsIterDef *rdef =
            &l->mod->iters[l->mod->structs[a.type.id].iter_def - 1];
        Type ety = type(rdef->item_type, rdef->item_sid);
        Wire flags = load(scalar(RS_TY_U32), offset(a.w, ITER_OFF_FLAGS), 0);
        Value lo = iter_load_value(l, a.w, ITER_OFF_STATE, ety);
        Value hi = iter_load_value(l, a.w, ITER_OFF_SECOND, ety);
        Value item = expression(l, list->items[0]);
        if (item.type.kind == RS_TY_PTR && item.type.id >= 0 &&
            (size_t)item.type.id < l->mod->ptr_count &&
            l->mod->ptrs[item.type.id].elem_type == ety.kind &&
            l->mod->ptrs[item.type.id].elem_struct_id == ety.id)
            item = fetch(l, ety, item.w, 0);
        else
            item = convert(l, ety, item);
        Wire ge = binary(l, RS_BIN_GE, item, lo).w;
        Wire le = binary(l, RS_BIN_LE, item, hi).w;
        Wire lt = binary(l, RS_BIN_LT, item, hi).w;
        Wire incl = cmp(CC_NE, op2(OP_AND, flags, num(ITER_FLAG_INCL)), num(0));
        Wire endok = mux(incl, le, lt);
        Wire res = op2(OP_AND, cmp(CC_NE, ge, num(0)),
                            cmp(CC_NE, endok, num(0)));
        return value(scalar(RS_TY_BOOL), res);
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        l->mod->structs[a.type.id].iter_def > 0 &&
        !lower_container_name_starts(l->mod->structs[a.type.id].name,
                                     l->mod->structs[a.type.id].name_len, "HashMap") &&
        !lower_container_name_starts(l->mod->structs[a.type.id].name,
                                     l->mod->structs[a.type.id].name_len, "BTreeMap"))
        return iter_method(l, e, a, list);
    if (a.type.kind == RS_TY_SLICE && e->type == RS_TY_STRUCT &&
        e->struct_id >= 0 && (size_t)e->struct_id < l->mod->struct_count &&
        l->mod->structs[e->struct_id].iter_def > 0 &&
        (l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_SLICE ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_MAP ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_FILTER ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_FILTER_MAP ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_SCAN ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_TAKE ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_SKIP ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_TAKE_WHILE ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_SKIP_WHILE ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_CHAIN ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_FLATTEN ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_ENUMERATE ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_ABSTRACT ||
         l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
             RS_ITER_STEP)) {
        Value sv = iter_slice_from_value_ex(
            l, a, slice_iter_want_ptr(e->u.method_call.receiver));
        /* Bound slice-typed iterators (`let mut it = v.into_iter()`)
         * would otherwise restart from a fresh state on every method
         * call: materialize the state into the binding on first use. */
        const RsExpr *recv2 = e->u.method_call.receiver;
        if (recv2 && recv2->kind == RS_EXPR_VAR &&
            recv2->binding < l->count &&
            l->locals[recv2->binding].value.type.kind == RS_TY_SLICE) {
            Binding *bp2 = &l->locals[recv2->binding];
            bp2->value = sv;
            bp2->memory = false;
            bp2->slots = false;
            bp2->live = WIRE_NONE;
        }
        return iter_method(l, e, sv, list);
    }
    /* A method call through a reference to a smart-pointer wrapper
     * (e.g. `&Box<dyn Trait>` from Option::as_ref()->unwrap()) first
     * dereferences the reference to the wrapper frame. */
    for (int pd9 = 0; pd9 < 4; pd9++) {
        if (a.type.kind != RS_TY_PTR || a.type.id < 0 ||
            (size_t)a.type.id >= l->mod->ptr_count)
            break;
        const RsPtrDef *ppd = &l->mod->ptrs[a.type.id];
        if (ppd->is_raw || ppd->is_nonnull)
            break;
        if (ppd->elem_type != RS_TY_STRUCT || ppd->elem_struct_id < 0 ||
            (size_t)ppd->elem_struct_id >= l->mod->struct_count)
            break;
        const RsStructDef *psd = &l->mod->structs[ppd->elem_struct_id];
        bool pw = lower_container_name_starts(psd->name, psd->name_len, "Box") ||
                  lower_container_name_starts(psd->name, psd->name_len, "Arc") ||
                  lower_container_name_starts(psd->name, psd->name_len, "Rc") ||
                  lower_container_name_starts(psd->name, psd->name_len, "RefCell") ||
                  lower_container_name_starts(psd->name, psd->name_len, "Mutex");
        if (!pw) break;
        Type wt = type(RS_TY_STRUCT, ppd->elem_struct_id);
        if (a.hi != WIRE_NONE) {
            a = fetch(l, wt, a.w, 0);
        } else {
            a = fetch(l, wt, a.w, 0);
        }
    }
    /* Unwrap Arc/Rc/Box layers so dyn dispatch below sees the
     * trait-object value (direct calls on Arc<Box<dyn Fn>>), except
     * methods owned by the smart-pointer wrapper itself. */
    if (named(e->u.method_call.name, e->u.method_call.name_len, "clone") ||
        named(e->u.method_call.name, e->u.method_call.name_len, "to_owned") ||
        named(e->u.method_call.name, e->u.method_call.name_len, "strong_count") ||
        named(e->u.method_call.name, e->u.method_call.name_len, "weak_count") ||
        named(e->u.method_call.name, e->u.method_call.name_len, "ptr_eq") ||
        named(e->u.method_call.name, e->u.method_call.name_len, "into_raw") ||
        named(e->u.method_call.name, e->u.method_call.name_len, "as_ptr")) {
        if (a.type.kind == RS_TY_STRUCT && list->count == 0 &&
            (named(e->u.method_call.name, e->u.method_call.name_len, "clone") ||
             named(e->u.method_call.name, e->u.method_call.name_len, "to_owned")))
            return a;
    }
    for (int uw9 = 0; uw9 < 3; uw9++) {
        if (a.type.kind != RS_TY_STRUCT || a.type.id < 0 ||
            (size_t)a.type.id >= l->mod->struct_count)
            break;
        const RsStructDef *wsd9 = &l->mod->structs[a.type.id];
        if (wsd9->field_count != 1 || wsd9->template_arg_count < 1) break;
        Type it9 = type(wsd9->template_args[0], wsd9->template_arg_sids[0]);
        it9.elem = wsd9->template_arg_elem_types[0];
        it9.elem_id = wsd9->template_arg_elem_sids[0];
        it9.len = wsd9->template_arg_array_lens[0];
        if (lower_container_name_starts(wsd9->name, wsd9->name_len, "Arc") ||
            lower_container_name_starts(wsd9->name, wsd9->name_len, "Rc")) {
            Wire ptr9 = load(scalar(RS_TY_PTR), a.w, 0);
            a = fetch(l, it9, ptr9, 0);
            continue;
        }
        if (lower_container_name_starts(wsd9->name, wsd9->name_len, "Box")) {
            Type ft9 = it9;
            Type fld9 = field_type(&wsd9->fields[0]);
            if (fld9.kind == RS_TY_PTR && fld9.id >= 0 &&
                (size_t)fld9.id < l->mod->ptr_count &&
                l->mod->ptrs[fld9.id].elem_type == RS_TY_DYN)
                ft9 = type(RS_TY_DYN, l->mod->ptrs[fld9.id].elem_struct_id);
            else if (fld9.kind == RS_TY_DYN)
                ft9 = fld9;
            if (record(l, it9) || ft9.kind == RS_TY_DYN) {
                a = fetch(l, ft9, a.w, (int)layout(l, a.type).offsets[0]);
                continue;
            }
        }
        break;
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count) {
        const RsStructDef *bsd = &l->mod->structs[a.type.id];
        if (bsd->field_count == 1 && bsd->fields[0].type == RS_TY_DYN &&
            RS_STR_PREFIX(bsd->name, bsd->name_len, "Box__") &&
            bsd->fields[0].struct_id >= 0 &&
            (size_t)bsd->fields[0].struct_id < l->mod->dyn_count) {
            Value inner = fetch(l, type(RS_TY_DYN, bsd->fields[0].struct_id), a.w, 0);
            if (list->count > MAX_CALL_ARGS)
                cf_micro_diag_error_at(e->span.line, e->span.col, "too many dyn method arguments");
            Value any_out;
            if (any_dyn_method(l, e, &any_out)) return any_out;
            return dyn_method(l, e, inner, list);
        }
    }
    if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->ptr_count &&
        l->mod->ptrs[a.type.id].elem_type == RS_TY_DYN &&
        l->mod->ptrs[a.type.id].elem_struct_id >= 0) {
        int dyn_id = l->mod->ptrs[a.type.id].elem_struct_id;
        /* Thin &dyn pointers point at a frame holding the fat
         * (data, hash) pair: fetch it. Fat &dyn values already
         * carry the pair in w/hi. Passing hi=0 here made every
         * hash branch miss and dyn_method fall through to fail(). */
        Value inner = a.hi != WIRE_NONE
            ? (Value){type(RS_TY_DYN, dyn_id), a.w, a.hi}
            : fetch(l, type(RS_TY_DYN, dyn_id), a.w, 0);
        Value any_out;
        if (any_dyn_method(l, e, &any_out)) return any_out;
        if (list->count > MAX_CALL_ARGS)
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "too many dyn method arguments");
        return dyn_method(l, e, inner, list);
    }
    if (a.type.kind == RS_TY_DYN) {
        Value any_out;
        if (any_dyn_method(l, e, &any_out)) return any_out;
        if (list->count > MAX_CALL_ARGS)
            cf_micro_diag_error_at(e->span.line, e->span.col, "too many dyn method arguments");
        return dyn_method(l, e, a, list);
    }
    {
        const char *cmn = e->u.method_call.name;
        size_t cml = e->u.method_call.name_len;
        bool is_cmp = RS_STR_EQ(cmn, cml, "cmp");
        bool is_pcmp = RS_STR_EQ(cmn, cml, "partial_cmp");
        bool is_boolcmp =
            (RS_STR_EQ(cmn, cml, "eq")) ||
            (RS_STR_EQ(cmn, cml, "ne")) ||
            (RS_STR_EQ(cmn, cml, "lt")) ||
            (RS_STR_EQ(cmn, cml, "le")) ||
            (RS_STR_EQ(cmn, cml, "gt")) ||
            (RS_STR_EQ(cmn, cml, "ge"));
        if (list->count == 1 && (is_cmp || is_pcmp || is_boolcmp)) {
            Value b = expression(l, list->items[0]);
            Wire ord = cmp_values(l, a, b, a.type);
            Type rt = expr_type(e);
            if (is_cmp) return value(rt, ord);
            if (is_pcmp) {
                if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                    (size_t)rt.id < l->mod->enum_count) {
                    const RsEnumDef *red = &l->mod->enums[rt.id];
                    int sv = rs_find_enum_variant(red, "Some", 4);
                    Wire dest = frame(l, rt);
                    tag_store(l, dest, rt, num(sv));
                    Type pt = variant_type(&red->variants[sv]);
                    put(l, dest, layout(l, rt).offsets[0], value(pt, ord));
                    return value(rt, dest);
                }
                return default_value(l, rt);
            }
            Wire cond = num(0);
            if (RS_STR_EQ(cmn, cml, "eq"))
                cond = cmp(CC_EQ, ord, num(1));
            else if (RS_STR_EQ(cmn, cml, "ne"))
                cond = cmp(CC_NE, ord, num(1));
            else if (RS_STR_EQ(cmn, cml, "lt"))
                cond = cmp(CC_EQ, ord, num(0));
            else if (RS_STR_EQ(cmn, cml, "le"))
                cond = cmp(CC_NE, ord, num(2));
            else if (RS_STR_EQ(cmn, cml, "gt"))
                cond = cmp(CC_EQ, ord, num(2));
            else if (RS_STR_EQ(cmn, cml, "ge"))
                cond = cmp(CC_NE, ord, num(0));
            return value(scalar(RS_TY_BOOL), cond);
        }
    }
    Value args[MAX_CALL_ARGS];
    if (list->count > MAX_CALL_ARGS) cf_micro_diag_error_at(e->span.line, e->span.col, "invalid builtin method");
    for (size_t i = 0; i < list->count; i++) args[i] = expression(l, list->items[i]);
    {
        int fsid9 = -1;
        if (a.type.kind == RS_TY_STRUCT) fsid9 = a.type.id;
        else if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
                 (size_t)a.type.id < l->mod->ptr_count &&
                 l->mod->ptrs[a.type.id].elem_type == RS_TY_STRUCT)
            fsid9 = l->mod->ptrs[a.type.id].elem_struct_id;
        if (fsid9 >= 0 && (size_t)fsid9 < l->mod->struct_count &&
            lower_container_name_starts(l->mod->structs[fsid9].name,
                                        l->mod->structs[fsid9].name_len, "File")) {
            const char *fmn9 = e->u.method_call.name;
            size_t fml9 = e->u.method_call.name_len;
            Type rt9 = expr_type(e);
            if (list->count == 0 &&
                (named(fmn9, fml9, "flush") || named(fmn9, fml9, "sync_all") ||
                 named(fmn9, fml9, "sync_data"))) {
                return lower_result_ok_value(l, rt9, unit());
            }
            Wire handle9 = load(scalar(RS_TY_PTR), a.w, 0);
            if (list->count == 0 && named(fmn9, fml9, "metadata")) {
                Type fm_p[1] = { scalar(RS_TY_PTR) };
                Wire fm_a[1] = { handle9 };
                Wire md9 = call(l, true,
                                runtime_cfrt_fn(l, "cf_rust_file_metadata",
                                                scalar(RS_TY_PTR), fm_p, 1),
                                scalar(RS_TY_PTR), fm_a, 1);
                return lower_handle_result(l, rt9, md9);
            }
            if (list->count == 1 &&
                (named(fmn9, fml9, "read") || named(fmn9, fml9, "read_exact"))) {
                Type st9; Wire data9 = WIRE_NONE, len9 = num(0); Type et9;
                if (!lower_slice_view(l, args[0], &st9, &data9, &len9, &et9)) {
                    data9 = args[0].w; len9 = num(0);
                }
                Type p9[3] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
                Wire a9[3] = { handle9, data9, len9 };
                Wire n9 = call(l, true,
                               runtime_cfrt_fn(l, "cf_rust_file_read",
                                               scalar(RS_TY_USIZE), p9, 3),
                               scalar(RS_TY_USIZE), a9, 3);
                if (named(fmn9, fml9, "read_exact"))
                    return lower_result_ok_value(l, rt9, unit());
                return lower_result_ok_value(l, rt9,
                                             value(scalar(RS_TY_USIZE), n9));
            }
            if (list->count == 1 &&
                (named(fmn9, fml9, "write") || named(fmn9, fml9, "write_all"))) {
                Type st9; Wire data9 = WIRE_NONE, len9 = num(0); Type et9;
                if (!lower_slice_view(l, args[0], &st9, &data9, &len9, &et9)) {
                    str_ptr_len(l, list->items[0], args[0], &data9, &len9);
                }
                Type p9[3] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
                Wire a9[3] = { handle9, data9, len9 };
                Wire n9 = call(l, true,
                               runtime_cfrt_fn(l, "cf_rust_file_write",
                                               scalar(RS_TY_USIZE), p9, 3),
                               scalar(RS_TY_USIZE), a9, 3);
                if (named(fmn9, fml9, "write_all"))
                    return lower_result_ok_value(l, rt9, unit());
                return lower_result_ok_value(l, rt9,
                                             value(scalar(RS_TY_USIZE), n9));
            }
            if (list->count == 1 &&
                (named(fmn9, fml9, "read_to_end") ||
                 named(fmn9, fml9, "read_to_string"))) {
                Wire outp9 = stack_bytes(l, 8, 8);
                Wire outl9 = stack_bytes(l, 8, 8);
                store(scalar(RS_TY_PTR), outp9, 0, num(0));
                store(scalar(RS_TY_USIZE), outl9, 0, num(0));
                Type p9[3] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
                Wire a9[3] = { handle9, outp9, outl9 };
                Wire rc9 = call(l, true,
                                runtime_cfrt_fn(l, "cf_rust_file_read_all",
                                                scalar(RS_TY_I32), p9, 3),
                                scalar(RS_TY_I32), a9, 3);
                Wire fp9 = load(scalar(RS_TY_PTR), outp9, 0);
                Wire fl9 = load(scalar(RS_TY_USIZE), outl9, 0);
                Wire vf9 = args[0].w;
                Type vb9[3] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
                Wire va9[3] = { vf9, fp9, fl9 };
                (void)call(l, true,
                           runtime_cfrt_fn(l, "cf_rust_vec_from_bytes",
                                           scalar(RS_TY_VOID), vb9, 3),
                           scalar(RS_TY_VOID), va9, 3);
                (void)rc9;
                return lower_result_ok_value(l, rt9,
                                             value(scalar(RS_TY_USIZE), fl9));
            }
        }
    }
    if (a.type.kind == RS_TY_SLICE && list->count == 0 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "metadata") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "symlink_metadata") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "read_dir") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "canonicalize"))) {
        Type rt = expr_type(e);
        if (named(e->u.method_call.name, e->u.method_call.name_len, "read_dir"))
            return lower_fs_readdir_result(l, rt, a.w, a.hi);
        if (named(e->u.method_call.name, e->u.method_call.name_len, "canonicalize"))
            return lower_fs_canonicalize_result(l, rt, a.w, a.hi);
        bool follow = !named(e->u.method_call.name, e->u.method_call.name_len,
                             "symlink_metadata");
        return lower_fs_metadata_result(l, rt, a.w, a.hi, follow);
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        (lower_container_name_starts(l->mod->structs[a.type.id].name,
                                     l->mod->structs[a.type.id].name_len, "Metadata") ||
         lower_container_name_starts(l->mod->structs[a.type.id].name,
                                     l->mod->structs[a.type.id].name_len, "FileType"))) {
        const char *mmn = e->u.method_call.name;
        size_t mml = e->u.method_call.name_len;
        Type rt = expr_type(e);
        bool is_metadata = lower_container_name_starts(
            l->mod->structs[a.type.id].name, l->mod->structs[a.type.id].name_len,
            "Metadata");
        if (is_metadata && list->count == 0 &&
            (named(mmn, mml, "dev") || named(mmn, mml, "ino") ||
             named(mmn, mml, "len") || named(mmn, mml, "mode") ||
             named(mmn, mml, "nlink") || named(mmn, mml, "uid") ||
             named(mmn, mml, "gid") || named(mmn, mml, "size"))) {
            int field = named(mmn, mml, "dev") ? 0 :
                        named(mmn, mml, "ino") ? 1 :
                        named(mmn, mml, "len") ? 2 :
                        named(mmn, mml, "mode") ? 3 :
                        named(mmn, mml, "nlink") ? 4 :
                        named(mmn, mml, "uid") ? 5 :
                        named(mmn, mml, "gid") ? 6 : 7;
            Wire mh = load(scalar(RS_TY_PTR), a.w, 0);
            Type fparms[2] = { scalar(RS_TY_PTR), scalar(RS_TY_I32) };
            Wire fargs[2] = { mh, num(field) };
            Wire fv = call(l, true,
                           runtime_cfrt_fn(l, "cf_rust_metadata_field",
                                           scalar(RS_TY_U64), fparms, 2),
                           scalar(RS_TY_U64), fargs, 2);
            return value(scalar(RS_TY_U64), fv);
        }
        if (list->count == 0 &&
            (named(mmn, mml, "is_dir") || named(mmn, mml, "is_file") ||
             named(mmn, mml, "is_symlink") || named(mmn, mml, "is_fifo") ||
             named(mmn, mml, "is_socket") || named(mmn, mml, "is_block_device") ||
             named(mmn, mml, "is_char_device"))) {
            int want = named(mmn, mml, "is_dir") ? 2 :
                       named(mmn, mml, "is_file") ? 1 :
                       named(mmn, mml, "is_symlink") ? 3 :
                       named(mmn, mml, "is_fifo") ? 5 :
                       named(mmn, mml, "is_socket") ? 6 :
                       named(mmn, mml, "is_block_device") ? 7 : 8;
            Wire kind;
            if (is_metadata) {
                Wire mh = load(scalar(RS_TY_PTR), a.w, 0);
                Type kp[1] = { scalar(RS_TY_PTR) };
                Wire ka[1] = { mh };
                kind = call(l, true,
                            runtime_cfrt_fn(l, "cf_rust_metadata_kind",
                                            scalar(RS_TY_I32), kp, 1),
                            scalar(RS_TY_I32), ka, 1);
            } else {
                kind = load(scalar(RS_TY_PTR), a.w, 0);
            }
            return value(scalar(RS_TY_BOOL), cmp(CC_EQ, kind, num(want)));
        }
        if (is_metadata && named(mmn, mml, "file_type") && list->count == 0) {
            Wire mh = load(scalar(RS_TY_PTR), a.w, 0);
            Type kp[1] = { scalar(RS_TY_PTR) };
            Wire ka[1] = { mh };
            Wire kind = call(l, true,
                             runtime_cfrt_fn(l, "cf_rust_metadata_kind",
                                             scalar(RS_TY_I32), kp, 1),
                             scalar(RS_TY_I32), ka, 1);
            Wire ft = frame(l, rt);
            copy_bytes(ft, WIRE_NONE, layout(l, rt).size);
            store(scalar(RS_TY_PTR), ft, 0, kind);
            return value(rt, ft);
        }
    }
    {
        int desid = -1;
        if (a.type.kind == RS_TY_STRUCT) desid = a.type.id;
        else if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
                 (size_t)a.type.id < l->mod->ptr_count &&
                 l->mod->ptrs[a.type.id].elem_type == RS_TY_STRUCT)
            desid = l->mod->ptrs[a.type.id].elem_struct_id;
        if (desid >= 0 && (size_t)desid < l->mod->struct_count &&
            lower_container_name_starts(l->mod->structs[desid].name,
                                        l->mod->structs[desid].name_len,
                                        "DirEntry")) {
            const char *dmn = e->u.method_call.name;
            size_t dml = e->u.method_call.name_len;
            if (list->count == 0 &&
                (named(dmn, dml, "path") || named(dmn, dml, "file_name") ||
                 named(dmn, dml, "file_type") || named(dmn, dml, "metadata") ||
                 named(dmn, dml, "ino"))) {
                Wire eh = load(scalar(RS_TY_PTR), a.w, 0);
                Type rt = expr_type(e);
                if (named(dmn, dml, "path")) {
                    Wire outl = stack_bytes(l, 8, 8);
                    Type ap[2] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
                    Wire aa[2] = { eh, outl };
                    Wire pp = call(l, true,
                                   runtime_cfrt_fn(l, "cf_rust_direntry_path",
                                                   scalar(RS_TY_PTR), ap, 2),
                                   scalar(RS_TY_PTR), aa, 2);
                    Wire pl = load(scalar(RS_TY_USIZE), outl, 0);
                    Wire pf = frame(l, rt);
                    copy_bytes(pf, WIRE_NONE, layout(l, rt).size);
                    store(scalar(RS_TY_PTR), pf, 0, pp);
                    store(scalar(RS_TY_USIZE), pf, 8, pl);
                    return value(rt, pf);
                }
                if (named(dmn, dml, "file_name")) {
                    Wire outl = stack_bytes(l, 8, 8);
                    Type ap[2] = { scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
                    Wire aa[2] = { eh, outl };
                    Wire np = call(l, true,
                                   runtime_cfrt_fn(l, "cf_rust_direntry_name",
                                                   scalar(RS_TY_PTR), ap, 2),
                                   scalar(RS_TY_PTR), aa, 2);
                    Wire nl = load(scalar(RS_TY_USIZE), outl, 0);
                    return (Value){rt, np, nl};
                }
                if (named(dmn, dml, "file_type")) {
                    Type ap[1] = { scalar(RS_TY_PTR) };
                    Wire aa[1] = { eh };
                    Wire kind = call(l, true,
                                     runtime_cfrt_fn(l, "cf_rust_direntry_kind",
                                                     scalar(RS_TY_I32), ap, 1),
                                     scalar(RS_TY_I32), aa, 1);
                    Wire ff = frame(l, rt);
                    copy_bytes(ff, WIRE_NONE, layout(l, rt).size);
                    store(scalar(RS_TY_PTR), ff, 0, kind);
                    return value(rt, ff);
                }
                if (named(dmn, dml, "metadata")) {
                    Type ap[2] = { scalar(RS_TY_PTR), scalar(RS_TY_I32) };
                    Wire aa[2] = { eh, num(0) };
                    Wire md = call(l, true,
                                   runtime_cfrt_fn(l, "cf_rust_direntry_metadata",
                                                   scalar(RS_TY_PTR), ap, 2),
                                   scalar(RS_TY_PTR), aa, 2);
                    return lower_handle_result(l, rt, md);
                }
                Type ap[1] = { scalar(RS_TY_PTR) };
                Wire aa[1] = { eh };
                Wire ino = call(l, true,
                                runtime_cfrt_fn(l, "cf_rust_direntry_ino",
                                                scalar(RS_TY_U64), ap, 1),
                                scalar(RS_TY_U64), aa, 1);
                return value(scalar(RS_TY_U64), ino);
            }
        }
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        lower_container_name_starts(l->mod->structs[a.type.id].name,
                                    l->mod->structs[a.type.id].name_len,
                                    "Condvar")) {
        const char *cmn = e->u.method_call.name;
        size_t cml = e->u.method_call.name_len;
        if (named(cmn, cml, "notify_one") || named(cmn, cml, "notify_all"))
            return unit();
        if (named(cmn, cml, "wait") && list->count == 1) {
            Type rt = expr_type(e);
            if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                (size_t)rt.id < l->mod->enum_count) {
                const RsEnumDef *red = &l->mod->enums[rt.id];
                int okv = rs_find_enum_variant(red, "Ok", 2);
                if (okv < 0) okv = 0;
                Wire dest = frame(l, rt);
                copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
                tag_store(l, dest, rt, num(okv));
                if (red->variants[okv].has_payload) {
                    Type pt = variant_type(&red->variants[okv]);
                    put(l, dest, (int)layout(l, rt).offsets[0],
                        convert(l, pt, args[0]));
                }
                return value(rt, dest);
            }
        }
        if (named(cmn, cml, "wait_timeout") && list->count == 2) {
            Type rt = expr_type(e);
            if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                (size_t)rt.id < l->mod->enum_count) {
                const RsEnumDef *red = &l->mod->enums[rt.id];
                int okv = rs_find_enum_variant(red, "Ok", 2);
                if (okv < 0) okv = 0;
                Wire dest = frame(l, rt);
                copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
                tag_store(l, dest, rt, num(okv));
                if (red->variants[okv].has_payload) {
                    Type pt = variant_type(&red->variants[okv]);
                    if (pt.kind == RS_TY_TUPLE && pt.id >= 0 &&
                        (size_t)pt.id < l->mod->tuple_count) {
                        Wire tf = frame(l, pt);
                        copy_bytes(tf, WIRE_NONE, layout(l, pt).size);
                        const RsTupleDef *td = &l->mod->tuples[pt.id];
                        Layout tl = layout(l, pt);
                        if (td->count >= 1) {
                            Type e0 = tuple_elem_type(td, 0);
                            put(l, tf, (int)tl.offsets[0],
                                convert(l, e0, args[0]));
                        }
                        if (td->count >= 2) {
                            Type e1 = tuple_elem_type(td, 1);
                            put(l, tf, (int)tl.offsets[1],
                                default_value(l, e1));
                        }
                        put(l, dest, (int)layout(l, rt).offsets[0],
                            value(pt, tf));
                    } else {
                        put(l, dest, (int)layout(l, rt).offsets[0],
                            default_value(l, pt));
                    }
                }
                return value(rt, dest);
            }
        }
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        list->count == 1 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "contains")) {
        const RsStructDef *rsd = &l->mod->structs[a.type.id];
        if (rsd->iter_def > 0 && (size_t)(rsd->iter_def - 1) < l->mod->iter_count &&
            l->mod->iters[rsd->iter_def - 1].kind == RS_ITER_RANGE) {
            const RsIterDef *rdef = &l->mod->iters[rsd->iter_def - 1];
            Type ety = type(rdef->item_type, rdef->item_sid);
            Wire flags = load(scalar(RS_TY_U32), offset(a.w, ITER_OFF_FLAGS), 0);
            Value lo = iter_load_value(l, a.w, ITER_OFF_STATE, ety);
            Value hi = iter_load_value(l, a.w, ITER_OFF_SECOND, ety);
            Value item = args[0];
            if (item.type.kind == RS_TY_PTR && item.type.id >= 0 &&
                (size_t)item.type.id < l->mod->ptr_count &&
                l->mod->ptrs[item.type.id].elem_type == ety.kind &&
                l->mod->ptrs[item.type.id].elem_struct_id == ety.id)
                item = fetch(l, ety, item.w, 0);
            else
                item = convert(l, ety, item);
            Wire ge = binary(l, RS_BIN_GE, item, lo).w;
            Wire le = binary(l, RS_BIN_LE, item, hi).w;
            Wire lt = binary(l, RS_BIN_LT, item, hi).w;
            Wire incl = cmp(CC_NE, op2(OP_AND, flags, num(ITER_FLAG_INCL)), num(0));
            Wire endok = mux(incl, le, lt);
            Wire res = op2(OP_AND, cmp(CC_NE, ge, num(0)),
                                cmp(CC_NE, endok, num(0)));
            return value(scalar(RS_TY_BOOL), res);
        }
        bool is_range = (lower_container_name_starts(rsd->name, rsd->name_len, "RangeInclusive") ||
                         lower_container_name_starts(rsd->name, rsd->name_len, "Range"));
        if (is_range && rsd->template_arg_count >= 1 && rsd->field_count >= 2) {
            bool incl = lower_container_name_starts(rsd->name, rsd->name_len, "RangeInclusive");
            Type ety = type(rsd->template_args[0], rsd->template_arg_sids[0]);
            Layout rl = layout(l, a.type);
            Value start = fetch(l, ety, a.w, (int)rl.offsets[0]);
            Value end = fetch(l, ety, a.w, (int)rl.offsets[1]);
            Value item = args[0];
            if (item.type.kind == RS_TY_PTR && item.type.id >= 0 &&
                (size_t)item.type.id < l->mod->ptr_count &&
                l->mod->ptrs[item.type.id].elem_type == ety.kind &&
                l->mod->ptrs[item.type.id].elem_struct_id == ety.id)
                item = fetch(l, ety, item.w, 0);
            else
                item = convert(l, ety, item);
            Wire ge = binary(l, RS_BIN_GE, item, start).w;
            Wire le = binary(l, incl ? RS_BIN_LE : RS_BIN_LT, item, end).w;
            Wire res = op2(OP_AND, cmp(CC_NE, ge, num(0)),
                                cmp(CC_NE, le, num(0)));
            if (incl && rsd->field_count >= 3) {
                Value ex = fetch(l, scalar(RS_TY_BOOL), a.w,
                                 (int)rl.offsets[2]);
                res = op2(OP_AND, res, cmp(CC_EQ, ex.w, num(0)));
            }
            return value(scalar(RS_TY_BOOL), res);
        }
    }
    /* The std operator traits (Add, BitAnd, ...) are ordinary methods on
     * primitives; lower them to the same operations as their operators. */
    if (a.type.kind >= RS_TY_BOOL && a.type.kind <= RS_TY_F64) {
        const char *mn = e->u.method_call.name;
        size_t ml = e->u.method_call.name_len;
        if (!list->count && (named(mn, ml, "not") || named(mn, ml, "neg"))) {
            bool neg = named(mn, ml, "neg");
            if (a.type.kind == RS_TY_BOOL && !neg)
                return value(a.type, op1(OP_LNOT, cmp(CC_NE, a.w, num(0))));
            if (fp(a.type) && neg)
                return value(a.type, node(OP_FNEG, FLAG_PURE | flags(a.type), 0,
                                           a.w, WIRE_NONE, WIRE_NONE, 0));
            return value(a.type, narrow(a.type, op1(neg ? OP_NEG : OP_BITNOT, a.w)));
        }
        if (list->count == 1) {
            RsBinaryOp op = RS_BIN_ADD;
            bool have = true;
            if (named(mn, ml, "add")) op = RS_BIN_ADD;
            else if (named(mn, ml, "sub")) op = RS_BIN_SUB;
            else if (named(mn, ml, "mul")) op = RS_BIN_MUL;
            else if (named(mn, ml, "div")) op = RS_BIN_DIV;
            else if (named(mn, ml, "rem")) op = RS_BIN_MOD;
            else if (named(mn, ml, "bitand")) op = RS_BIN_BITAND;
            else if (named(mn, ml, "bitor")) op = RS_BIN_BITOR;
            else if (named(mn, ml, "bitxor")) op = RS_BIN_BITXOR;
            else if (named(mn, ml, "shl")) op = RS_BIN_SHL;
            else if (named(mn, ml, "shr")) op = RS_BIN_SHR;
            else have = false;
            if (have)
                return binary(l, op, a, convert(l, a.type, args[0]));
        }
    }
    if ((named(e->u.method_call.name, e->u.method_call.name_len, "write_all") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "write_fmt") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "flush") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "write")) &&
        expr_type(e).kind == RS_TY_ENUM) {
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
        return default_value(l, expr_type(e));
    }
    if (named(e->u.method_call.name, e->u.method_call.name_len, "into") &&
        !list->count) {
        Type rt = expr_type(e);
        if (rt.kind == a.type.kind && rt.id == a.type.id) return a;
        if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int some = rs_find_enum_variant(red, "Some", 4);
            if (some >= 0) {
                Wire dest = frame(l, rt);
                tag_store(l, dest, rt, num(some));
                Type pt = variant_type(&red->variants[some]);
                put(l, dest, layout(l, rt).offsets[0],
                    convert(l, pt, a));
                return value(rt, dest);
            }
        }
        if ((rt.kind == RS_TY_STRUCT || rt.kind == RS_TY_ENUM) &&
            (a.type.kind == RS_TY_STRUCT || a.type.kind == RS_TY_ENUM) &&
            !rs_type_is_unresolved(rt.kind) &&
            !rs_type_is_unresolved(a.type.kind)) {
            int fid = lower_find_matching_from_fn(l, rt, a.type);
            if (fid >= 0) {
                Wire argv[2];
                unsigned n = 0;
                argv[n++] = a.w;
                if (pair(a.type)) argv[n++] = a.hi;
                return call_fn_value(l, fid, rt, argv, n);
            }
            if (rt.kind == RS_TY_STRUCT && a.type.kind == RS_TY_STRUCT) {
                Layout tl = layout(l, rt), al = layout(l, a.type);
                if (tl.size == al.size) {
                    Wire dest = frame(l, rt);
                    copy_bytes(dest, a.w, tl.size);
                    return value(rt, dest);
                }
            }
        }
        return convert(l, rt, a);
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count) {
        const RsStructDef *csd = &l->mod->structs[a.type.id];
        bool container =
            lower_container_name_starts(csd->name, csd->name_len, "Vec") ||
            lower_container_name_starts(csd->name, csd->name_len, "SmallVec") ||
            lower_container_name_starts(csd->name, csd->name_len, "VecDeque") ||
            lower_container_name_starts(csd->name, csd->name_len, "HashMap") ||
            lower_container_name_starts(csd->name, csd->name_len, "BTreeMap") ||
            lower_container_name_starts(csd->name, csd->name_len, "HashSet") ||
            lower_container_name_starts(csd->name, csd->name_len, "BTreeSet") ||
            lower_struct_is_string_like(csd);
        if (lower_container_name_starts(csd->name, csd->name_len, "PathBuf")) {
            const char *pmn = e->u.method_call.name;
            size_t pml = e->u.method_call.name_len;
            if (list->count == 0 &&
                (named(pmn, pml, "metadata") ||
                 named(pmn, pml, "symlink_metadata") ||
                 named(pmn, pml, "read_dir") ||
                 named(pmn, pml, "canonicalize"))) {
                Wire pd = load(scalar(RS_TY_PTR), a.w, 0);
                Wire pl = load(scalar(RS_TY_USIZE), a.w, 8);
                Type rt = expr_type(e);
                if (named(pmn, pml, "read_dir"))
                    return lower_fs_readdir_result(l, rt, pd, pl);
                if (named(pmn, pml, "canonicalize"))
                    return lower_fs_canonicalize_result(l, rt, pd, pl);
                bool follow = !named(pmn, pml, "symlink_metadata");
                return lower_fs_metadata_result(l, rt, pd, pl, follow);
            }
            if (list->count == 1 && named(pmn, pml, "push")) {
                Wire data = load(scalar(RS_TY_PTR), a.w, 0);
                Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
                Value av = expression(l, list->items[0]);
                Wire bd, bl;
                str_ptr_len(l, list->items[0], av, &bd, &bl);
                Wire outl = stack_bytes(l, 8, 8);
                Type p[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                              scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                              scalar(RS_TY_PTR) };
                Wire ca[5] = { data, len, bd, bl, outl };
                Wire np = call(l, true,
                               runtime_cfrt_fn(l, "cf_rust_path_join",
                                               scalar(RS_TY_PTR), p, 5),
                               scalar(RS_TY_PTR), ca, 5);
                Wire nl = load(scalar(RS_TY_USIZE), outl, 0);
                store(scalar(RS_TY_PTR), a.w, 0, np);
                store(scalar(RS_TY_USIZE), a.w, 8, nl);
                return unit();
            }
            if (list->count == 1 && named(pmn, pml, "extend")) {
                /* PathBuf::extend(iter): push each item in turn. */
                Value itv = expression(l, list->items[0]);
                int iid = -1;
                if (itv.type.kind == RS_TY_STRUCT && itv.type.id >= 0 &&
                    (size_t)itv.type.id < l->mod->struct_count)
                    iid = l->mod->structs[itv.type.id].iter_def - 1;
                                if (iid < 0 && (itv.type.kind == RS_TY_SLICE ||
                                itv.type.kind == RS_TY_ARRAY)) {
                    /* Vec::iter() is modeled as a slice: index over it. */
                    Type et = element(l, itv.type);
                    Binding idxb = temporary(l, scalar(RS_TY_USIZE));
                    set(l, idxb, value(scalar(RS_TY_USIZE), num(0)));
                    unsigned lp = label(), done = label();
                    mark(lp);
                    Wire slen = itv.type.kind == RS_TY_SLICE
                                    ? itv.hi : num((int64_t)itv.type.len);
                    branch(OP_BRNZ, cmp(CC_GE, get(l, idxb).w, slen), done);
                    Wire addr = indexed(l, itv.w, et, get(l, idxb).w);
                    Wire idata, ilen;
                    if (et.kind == RS_TY_PTR) {
                        Wire pw = load(scalar(RS_TY_PTR), addr, 0);
                        idata = load(scalar(RS_TY_PTR), pw, 0);
                        ilen = load(scalar(RS_TY_USIZE), pw, 8);
                    } else {
                        idata = load(scalar(RS_TY_PTR), addr, 0);
                        ilen = load(scalar(RS_TY_USIZE), addr, 8);
                    }
                    Wire data = load(scalar(RS_TY_PTR), a.w, 0);
                    Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
                    Wire outl = stack_bytes(l, 8, 8);
                    Type p[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                                  scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                                  scalar(RS_TY_PTR) };
                    Wire ca[5] = { data, len, idata, ilen, outl };
                    Wire np = call(l, true,
                                   runtime_cfrt_fn(l, "cf_rust_path_join",
                                                   scalar(RS_TY_PTR), p, 5),
                                   scalar(RS_TY_PTR), ca, 5);
                    Wire nl = load(scalar(RS_TY_USIZE), outl, 0);
                    store(scalar(RS_TY_PTR), a.w, 0, np);
                    store(scalar(RS_TY_USIZE), a.w, 8, nl);
                    set(l, idxb, value(scalar(RS_TY_USIZE),
                                       op2(OP_ADD, get(l, idxb).w, num(1))));
                    jump(lp);
                    mark(done);
                    return unit();
                }
                if (iid >= 0 && (size_t)iid < l->mod->iter_count) {
                    const RsIterDef *idef = &l->mod->iters[iid];
                    unsigned lp = label(), done = label(), have = label();
                    mark(lp);
                    Value opt = iter_next_option(l, iid, itv.w);
                    const RsEnumDef *oed = &l->mod->enums[opt.type.id];
                    int osome = rs_find_enum_variant(oed, "Some", 4);
                    branch(OP_BRNZ, cmp(CC_EQ, tag(l, opt), num(osome)), have);
                    jump(done);
                    mark(have);
                    Value item = payload(l, opt, osome);
                    Wire idata, ilen;
                    if (item.type.kind == RS_TY_PTR) {
                        Wire pw = item.w;
                        /* &OsString/&Path: pointee frame holds (ptr,len) */
                        idata = load(scalar(RS_TY_PTR), pw, 0);
                        ilen = load(scalar(RS_TY_USIZE), pw, 8);
                    } else {
                        idata = load(scalar(RS_TY_PTR), item.w, 0);
                        ilen = load(scalar(RS_TY_USIZE), item.w, 8);
                    }
                    Wire data = load(scalar(RS_TY_PTR), a.w, 0);
                    Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
                    Wire outl = stack_bytes(l, 8, 8);
                    Type p[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                                  scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                                  scalar(RS_TY_PTR) };
                    Wire ca[5] = { data, len, idata, ilen, outl };
                    Wire np = call(l, true,
                                   runtime_cfrt_fn(l, "cf_rust_path_join",
                                                   scalar(RS_TY_PTR), p, 5),
                                   scalar(RS_TY_PTR), ca, 5);
                    Wire nl = load(scalar(RS_TY_USIZE), outl, 0);
                    store(scalar(RS_TY_PTR), a.w, 0, np);
                    store(scalar(RS_TY_USIZE), a.w, 8, nl);
                    (void)idef;
                    jump(lp);
                    mark(done);
                }
                return unit();
            }
            if (list->count == 0 && named(pmn, pml, "pop")) {
                Wire data = load(scalar(RS_TY_PTR), a.w, 0);
                Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
                Wire outl = stack_bytes(l, 8, 8);
                Type p[3] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                              scalar(RS_TY_PTR) };
                Wire ca[3] = { data, len, outl };
                Wire ok = call(l, true,
                               runtime_cfrt_fn(l, "cf_rust_path_pop_len",
                                               scalar(RS_TY_I32), p, 3),
                               scalar(RS_TY_I32), ca, 3);
                unsigned skip = label();
                branch(OP_BRZ, ok, skip);
                store(scalar(RS_TY_USIZE), a.w, 8,
                      load(scalar(RS_TY_USIZE), outl, 0));
                mark(skip);
                return value(scalar(RS_TY_BOOL), cmp(CC_NE, ok, num(0)));
            }
            if (list->count == 1 && named(pmn, pml, "set_extension")) {
                Wire data = load(scalar(RS_TY_PTR), a.w, 0);
                Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
                Value ev = expression(l, list->items[0]);
                Wire ed, el;
                str_ptr_len(l, list->items[0], ev, &ed, &el);
                Wire outl = stack_bytes(l, 8, 8);
                Wire okslot = stack_bytes(l, 4, 4);
                Type p[6] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                              scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                              scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
                Wire ca[6] = { data, len, ed, el, outl, okslot };
                Wire np = call(l, true,
                               runtime_cfrt_fn(l, "cf_rust_path_with_extension",
                                               scalar(RS_TY_PTR), p, 6),
                               scalar(RS_TY_PTR), ca, 6);
                Wire ok = load(scalar(RS_TY_I32), okslot, 0);
                unsigned skip = label();
                branch(OP_BRZ, ok, skip);
                store(scalar(RS_TY_PTR), a.w, 0, np);
                store(scalar(RS_TY_USIZE), a.w, 8,
                      load(scalar(RS_TY_USIZE), outl, 0));
                mark(skip);
                return value(scalar(RS_TY_BOOL), cmp(CC_NE, ok, num(0)));
            }
            if (list->count == 1 && named(pmn, pml, "set_file_name")) {
                Wire data = load(scalar(RS_TY_PTR), a.w, 0);
                Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
                Value ev = expression(l, list->items[0]);
                Wire ed, el;
                str_ptr_len(l, list->items[0], ev, &ed, &el);
                Wire ps = stack_bytes(l, 8, 8);
                Wire pe = stack_bytes(l, 8, 8);
                Type pp[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                               scalar(RS_TY_I32), scalar(RS_TY_PTR),
                               scalar(RS_TY_PTR) };
                Wire pa[5] = { data, len, num(1), ps, pe };
                Wire hok = call(l, true,
                                runtime_cfrt_fn(l, "cf_rust_path_part",
                                                scalar(RS_TY_I32), pp, 5),
                                scalar(RS_TY_I32), pa, 5);
                Binding basep = temporary(l, scalar(RS_TY_PTR));
                Binding basel = temporary(l, scalar(RS_TY_USIZE));
                set(l, basep, value(scalar(RS_TY_PTR), data));
                set(l, basel, value(scalar(RS_TY_USIZE), len));
                unsigned noparent = label();
                branch(OP_BRZ, hok, noparent);
                set(l, basep, value(scalar(RS_TY_PTR),
                                    op2(OP_ADD, data,
                                        load(scalar(RS_TY_USIZE), ps, 0))));
                set(l, basel, value(scalar(RS_TY_USIZE),
                                    load(scalar(RS_TY_USIZE), pe, 0)));
                mark(noparent);
                Wire outl = stack_bytes(l, 8, 8);
                Type jp[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                               scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                               scalar(RS_TY_PTR) };
                Wire ja[5] = { get(l, basep).w, get(l, basel).w,
                               ed, el, outl };
                Wire np = call(l, true,
                               runtime_cfrt_fn(l, "cf_rust_path_join",
                                               scalar(RS_TY_PTR), jp, 5),
                               scalar(RS_TY_PTR), ja, 5);
                store(scalar(RS_TY_PTR), a.w, 0, np);
                store(scalar(RS_TY_USIZE), a.w, 8,
                      load(scalar(RS_TY_USIZE), outl, 0));
                return unit();
            }
        }
        if (lower_struct_is_string_like(csd)) {
            Wire sdata = load(scalar(RS_TY_PTR), a.w, 0);
            Wire slen = load(scalar(RS_TY_USIZE), a.w, 8);
            Value sv = { value(scalar(RS_TY_U8), sdata).type, sdata, slen };
            bool handled = false;
            Value rv = lower_str_extra(l, e, sv, args, &handled);
            if (handled) return rv;
        }
        if (lower_struct_is_string_like(csd) &&
            list->count == 1 &&
            (named(e->u.method_call.name, e->u.method_call.name_len, "contains") ||
             named(e->u.method_call.name, e->u.method_call.name_len, "starts_with") ||
             named(e->u.method_call.name, e->u.method_call.name_len, "ends_with"))) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            Wire hdata9 = load(scalar(RS_TY_PTR), a.w, 0);
            Wire hlen9 = load(scalar(RS_TY_USIZE), a.w, 8);
            Wire ndata9, nlen9;
            Value needle9 = expression(l, list->items[0]);

            str_pattern_bytes(l, list->items[0], needle9, &ndata9, &nlen9);
            int mode9 = named(e->u.method_call.name, e->u.method_call.name_len,
                              "starts_with") ? 1
                : named(e->u.method_call.name, e->u.method_call.name_len,
                        "ends_with") ? 2 : 0;

            return str_search9(l, hdata9, hlen9, ndata9, nlen9, mode9);
        }
        if (lower_container_name_starts(csd->name, csd->name_len, "String") &&
            list->count == 0 &&
            named(e->u.method_call.name, e->u.method_call.name_len,
                  "split_whitespace")) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            Type rt = expr_type(e);
            if (rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
                (size_t)rt.id < l->mod->struct_count &&
                l->mod->structs[rt.id].iter_def > 0) {
                int did = l->mod->structs[rt.id].iter_def - 1;
                Wire dest = frame(l, rt);
                Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
                Wire slen = load(scalar(RS_TY_USIZE), a.w, 8);
                store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
                store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
                      num((uint64_t)did + 1));
                store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, ptr);
                store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, slen);
                store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
                return value(rt, dest);
            }
            return default_value(l, rt);
        }
        if (lower_container_name_starts(csd->name, csd->name_len, "String") &&
            list->count == 0 &&
            (named(e->u.method_call.name, e->u.method_call.name_len, "as_str") ||
             named(e->u.method_call.name, e->u.method_call.name_len, "as_bytes"))) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            Type rt = expr_type(e);
            Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
            Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
            return (Value){rt, ptr, len};
        }
        if ((lower_container_name_starts(csd->name, csd->name_len, "String") ||
             lower_container_name_starts(csd->name, csd->name_len, "OsString")) &&
            list->count == 0 &&
            (named(e->u.method_call.name, e->u.method_call.name_len, "into_bytes") ||
             named(e->u.method_call.name, e->u.method_call.name_len, "into_vec"))) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            Type rt = expr_type(e);
            Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
            Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
            int sid = rs_intern_slice(l->mod, RS_TY_U8, -1, false);
            Value sv = {type(RS_TY_SLICE, sid), ptr, len};
            return vec_from_value(l, rt, scalar(RS_TY_U8), sv);
        }
        if (container && list->count == 1 &&
            named(e->u.method_call.name, e->u.method_call.name_len, "join")) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            return default_value(l, expr_type(e));
        }
        if (container) {
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            bool map_container =
                lower_container_name_starts(csd->name, csd->name_len, "HashMap") ||
                lower_container_name_starts(csd->name, csd->name_len, "BTreeMap");
            bool set_container =
                lower_container_name_starts(csd->name, csd->name_len, "HashSet") ||
                lower_container_name_starts(csd->name, csd->name_len, "BTreeSet");
            if (set_container && csd->template_arg_count >= 1) {
                Type kt9 = type(csd->template_args[0],
                                csd->template_arg_sids[0]);
                kt9.elem = csd->template_arg_elem_types[0];
                kt9.elem_id = csd->template_arg_elem_sids[0];
                kt9.len = csd->template_arg_array_lens[0];
                Wire handle9 = load(scalar(RS_TY_PTR), a.w, 0);
                if (list->count == 1 &&
                    (RS_STR_EQ(mn, ml, "contains") ||
                     RS_STR_EQ(mn, ml, "remove"))) {
                    RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                    Wire kd = WIRE_NONE, kl = num(0);
                    lower_map_key_view_ex(l, list->items[0], kt9, &kd, &kl,
                                          NULL);
                    if (RS_STR_EQ(mn, ml, "contains")) {
                        Wire ga[3] = { handle9, kd, kl };
                        Wire found = vec_cfrt_call(l, "cf_map_get",
                                                   scalar(RS_TY_PTR), ga, 3);
                        return value(scalar(RS_TY_BOOL),
                                     cmp(CC_NE, found, num(0)));
                    }
                    Wire dummy = frame(l, scalar(RS_TY_U64));
                    copy_bytes(dummy, WIRE_NONE, 8);
                    Wire ra[4] = { handle9, kd, kl, dummy };
                    Wire had = vec_cfrt_call(l, "cf_map_remove",
                                             scalar(RS_TY_U64), ra, 4);
                    return value(scalar(RS_TY_BOOL),
                                 cmp(CC_NE, had, num(0)));
                }
                if (list->count == 1 && RS_STR_EQ(mn, ml, "insert")) {
                    RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                    Wire kd = WIRE_NONE, kl = num(0);
                    lower_map_key_view_ex(l, list->items[0], kt9, &kd, &kl,
                                          NULL);
                    unsigned have9 = label();
                    branch(OP_BRNZ, cmp(CC_NE, handle9, num(0)), have9);
                    {
                        int ksz = (int)layout(l, kt9).size;
                        Wire na9[2] = { num(ksz ? ksz : 8), num(8) };
                        handle9 = vec_cfrt_call(l, "cf_map_new",
                                                scalar(RS_TY_PTR), na9, 2);
                        if (lower_container_name_starts(csd->name,
                                                        csd->name_len,
                                                        "BTreeSet")) {
                            lower_map_mark_order(l, csd, kt9, handle9);
                        }
                        store(scalar(RS_TY_PTR), a.w, 0, handle9);
                    }
                    mark(have9);
                    handle9 = load(scalar(RS_TY_PTR), a.w, 0);
                    Wire vtmp = frame(l, scalar(RS_TY_U64));
                    copy_bytes(vtmp, WIRE_NONE, 8);
                    Wire old = frame(l, scalar(RS_TY_U64));
                    copy_bytes(old, WIRE_NONE, 8);
                    Wire ia[5] = { handle9, kd, kl, vtmp, old };
                    Wire had = vec_cfrt_call(l, "cf_map_insert",
                                             scalar(RS_TY_U64), ia, 5);
                    return value(scalar(RS_TY_BOOL), cmp(CC_EQ, had, num(0)));
                }
                if (list->count == 0 &&
                    (RS_STR_EQ(mn, ml, "len") ||
                     RS_STR_EQ(mn, ml, "is_empty") ||
                     RS_STR_EQ(mn, ml, "clear"))) {
                    RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                    if (RS_STR_EQ(mn, ml, "clear")) {
                        Wire ca[1] = { handle9 };
                        (void)vec_cfrt_call(l, "cf_map_clear",
                                            scalar(RS_TY_VOID), ca, 1);
                        return unit();
                    }
                    Wire la[1] = { handle9 };
                    Wire lw = vec_cfrt_call(l, "cf_map_len",
                                            scalar(RS_TY_USIZE), la, 1);
                    if (RS_STR_EQ(mn, ml, "is_empty"))
                        return value(scalar(RS_TY_BOOL),
                                     cmp(CC_EQ, lw, num(0)));
                    return value(scalar(RS_TY_USIZE), lw);
                }
            }
            if (map_container && csd->template_arg_count >= 2) {
                /* HashMap via the CFRT cf_map_* byte-keyed table. */
                Type kt9 = type(csd->template_args[0],
                                csd->template_arg_sids[0]);
                kt9.elem = csd->template_arg_elem_types[0];
                kt9.elem_id = csd->template_arg_elem_sids[0];
                kt9.len = csd->template_arg_array_lens[0];
                Type vt9 = type(csd->template_args[1],
                                csd->template_arg_sids[1]);
                vt9.elem = csd->template_arg_elem_types[1];
                vt9.elem_id = csd->template_arg_elem_sids[1];
                vt9.len = csd->template_arg_array_lens[1];
                /* &slice keys/values are PTR-to-SLICE in the checker
                 * but stored as fat (data, len) pairs. */
                {
                    Type *parts9[2] = { &kt9, &vt9 };
                    for (int pi9 = 0; pi9 < 2; pi9++) {
                        Type *tp9 = parts9[pi9];
                        if (tp9->kind == RS_TY_PTR && tp9->id >= 0 &&
                            (size_t)tp9->id < l->mod->ptr_count &&
                            l->mod->ptrs[tp9->id].elem_type == RS_TY_SLICE &&
                            l->mod->ptrs[tp9->id].elem_struct_id >= 0 &&
                            (size_t)l->mod->ptrs[tp9->id].elem_struct_id <
                                l->mod->slice_count) {
                            const RsSliceDef *sd9 =
                                &l->mod->slices[l->mod->ptrs[tp9->id]
                                                    .elem_struct_id];
                            int sid9 = tp9->id >= 0
                                ? l->mod->ptrs[tp9->id].elem_struct_id
                                : -1;
                            *tp9 = type(RS_TY_SLICE, sid9);
                            tp9->elem = sd9->elem_type;
                            tp9->elem_id = sd9->elem_struct_id;
                        }
                    }
                }
                Wire handle9 = load(scalar(RS_TY_PTR), a.w, 0);
                if (list->count == 0 &&
                    lower_container_name_starts(csd->name, csd->name_len, "BTreeMap") &&
                    (RS_STR_EQ(mn, ml, "first_key_value") ||
                     RS_STR_EQ(mn, ml, "last_key_value"))) {
                    Type rt = expr_type(e);
                    const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                                            (size_t)rt.id < l->mod->enum_count)
                                               ? &l->mod->enums[rt.id] : NULL;
                    if (!red) return default_value(l, rt);
                    int sv = rs_find_enum_variant(red, "Some", 4);
                    int nv = rs_find_enum_variant(red, "None", 4);
                    if (sv < 0 || nv < 0) return default_value(l, rt);
                    if (handle9 == WIRE_NONE) handle9 = num(0);
                    Type mpt[1] = { scalar(RS_TY_PTR) };
                    Wire ma[1] = { handle9 };
                    Wire mlen = call(l, true,
                                     runtime_cfrt_fn(l, "cf_map_len",
                                                     scalar(RS_TY_USIZE), mpt, 1),
                                     scalar(RS_TY_USIZE), ma, 1);
                    Wire ord = RS_STR_EQ(mn, ml, "last_key_value")
                                   ? op2(OP_SUB, mlen, num(1)) : num(0);
                    Type pt = variant_type(&red->variants[sv]);
                    RsIterDef md;
                    memset(&md, 0, sizeof(md));
                    md.item_type = pt.kind;
                    md.item_sid = pt.id;
                    md.state_type = kt9.kind;
                    md.state_sid = kt9.id;
                    md.base_elem_type = vt9.kind;
                    md.base_elem_sid = vt9.id;
                    md.map_mode = 0;
                    Wire dest = frame(l, rt);
                    Layout rl = layout(l, rt);
                    unsigned empty = label(), have = label(), done = label();
                    branch(OP_BRZ, mlen, empty);
                    mark(have);
                    Value tv = iter_map_entry_value(l, &md, handle9, ord);
                    tag_store(l, dest, rt, num(sv));
                    put(l, dest, (int)rl.offsets[0], tv);
                    jump(done);
                    mark(empty);
                    tag_store(l, dest, rt, num(nv));
                    put(l, dest, (int)rl.offsets[0],
                        default_value(l, variant_type(&red->variants[nv])));
                    mark(done);
                    return value(rt, dest);
                }
                if (list->count == 1 &&
                    lower_container_name_starts(csd->name, csd->name_len, "BTreeMap") &&
                    (RS_STR_EQ(mn, ml, "range") ||
                     RS_STR_EQ(mn, ml, "range_mut"))) {
                    RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                    Type rt = expr_type(e);
                    if (handle9 == WIRE_NONE) handle9 = num(0);
                    const RsExpr *re = list->items[0];
                    const RsExpr *lo_e = NULL, *hi_e = NULL;
                    bool hi_incl = false;
                    if (re && re->kind == RS_EXPR_RANGE) {
                        lo_e = re->u.range_expr.lo;
                        hi_e = re->u.range_expr.hi;
                        hi_incl = re->u.range_expr.inclusive;
                    }
                    Type mpt[1] = { scalar(RS_TY_PTR) };
                    Wire ma[1] = { handle9 };
                    Wire mlen = call(l, true,
                                     runtime_cfrt_fn(l, "cf_map_len",
                                                     scalar(RS_TY_USIZE), mpt, 1),
                                     scalar(RS_TY_USIZE), ma, 1);
                    Wire start = num(0), end = mlen;
                    if (lo_e) {
                        Wire kd = WIRE_NONE, kl = num(0);
                        lower_map_key_view(l, lo_e, kt9, &kd, &kl);
                        Wire ra[4] = { handle9, kd, kl, num(0) };
                        start = vec_cfrt_call(l, "cf_map_bound",
                                              scalar(RS_TY_USIZE), ra, 4);
                    }
                    if (hi_e) {
                        Wire hd = WIRE_NONE, hl = num(0);
                        lower_map_key_view(l, hi_e, kt9, &hd, &hl);
                        Wire ra[4] = { handle9, hd, hl, num(hi_incl ? 1 : 0) };
                        end = vec_cfrt_call(l, "cf_map_bound",
                                            scalar(RS_TY_USIZE), ra, 4);
                    }
                    Wire dest = frame(l, rt);
                    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
                    store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, handle9);
                    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0,
                          op2(OP_SUB, end, start));
                    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
                    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_MBASE), 0, start);
                    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_MEND), 0, end);
                    int idef = (rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
                                (size_t)rt.id < l->mod->struct_count &&
                                l->mod->structs[rt.id].iter_def > 0)
                                   ? l->mod->structs[rt.id].iter_def - 1 : -1;
                    if (idef >= 0)
                        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
                              num((uint64_t)idef + 1));
                    return value(rt, dest);
                }
                if (list->count == 1 && RS_STR_EQ(mn, ml, "get_key_value")) {
                    RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                    if (handle9 == WIRE_NONE) handle9 = num(0);
                    Wire kd = WIRE_NONE, kl = num(0);
                    Value kv;
                    lower_map_key_view_ex(l, list->items[0], kt9, &kd, &kl, &kv);
                    Wire gargs[3] = { handle9, kd, kl };
                    Wire got = vec_cfrt_call(l, "cf_map_get", scalar(RS_TY_PTR),
                                             gargs, 3);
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
                    unsigned empty = label(), done = label();
                    branch(OP_BRZ, got, empty);
                    {
                        Type pt = variant_type(&red->variants[sv]);
                        Wire tf = frame(l, pt);
                        Layout tl = layout(l, pt);
                        put(l, tf, (int)tl.offsets[0], kv);
                        put(l, tf, (int)tl.offsets[1], fetch(l, vt9, got, 0));
                        tag_store(l, dest, rt, num(sv));
                        put(l, dest, (int)rl.offsets[0], value(pt, tf));
                        jump(done);
                    }
                    mark(empty);
                    tag_store(l, dest, rt, num(nv));
                    put(l, dest, (int)rl.offsets[0],
                        default_value(l, variant_type(&red->variants[nv])));
                    mark(done);
                    return value(rt, dest);
                }
                if (RS_STR_EQ(mn, ml, "entry") && list->count == 1) {
                    if (handle9 == WIRE_NONE) handle9 = num(0);
                    unsigned have9 = label();
                    branch(OP_BRNZ, cmp(CC_NE, handle9, num(0)), have9);
                    {
                        Wire na9[2] = {
                            num((int64_t)(layout(l, kt9).size ? layout(l, kt9).size : 8)),
                            num((int64_t)(layout(l, vt9).size ? layout(l, vt9).size : 8))
                        };
                        handle9 = vec_cfrt_call(l, "cf_map_new",
                                                scalar(RS_TY_PTR), na9, 2);
                        lower_map_mark_order(l, csd, kt9, handle9);
                        store(scalar(RS_TY_PTR), a.w, 0, handle9);
                    }
                    mark(have9);
                    handle9 = load(scalar(RS_TY_PTR), a.w, 0);
                    Type rt = expr_type(e);
                    if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                        (size_t)rt.id < l->mod->enum_count) {
                        const RsEnumDef *ed = &l->mod->enums[rt.id];
                        int occ = rs_find_enum_variant(ed, "Occupied", 8);
                        int vac = rs_find_enum_variant(ed, "Vacant", 6);
                        if (occ < 0) occ = 0;
                        if (vac < 0) vac = 1;
                        Wire kd = WIRE_NONE, kl = WIRE_NONE;
                        lower_map_key_view(l, list->items[0], kt9, &kd, &kl);
                        Wire ga[3] = { handle9, kd, kl };
                        Wire got = vec_cfrt_call(l, "cf_map_get",
                                                 scalar(RS_TY_PTR), ga, 3);
                        Type opt = variant_type(&ed->variants[occ]);
                        Type vpt = variant_type(&ed->variants[vac]);
                        Wire opay = frame(l, opt);
                        Wire vpay = frame(l, vpt);
                        Layout ol = layout(l, opt);
                        Layout vl = layout(l, vpt);
                        store(scalar(RS_TY_PTR), opay, (int)ol.offsets[0], handle9);
                        store(scalar(RS_TY_PTR), opay, (int)ol.offsets[1], kd);
                        store(scalar(RS_TY_USIZE), opay, (int)ol.offsets[2], kl);
                        store(scalar(RS_TY_PTR), opay, (int)ol.offsets[3], got);
                        store(scalar(RS_TY_PTR), vpay, (int)vl.offsets[0], handle9);
                        store(scalar(RS_TY_PTR), vpay, (int)vl.offsets[1], kd);
                        store(scalar(RS_TY_USIZE), vpay, (int)vl.offsets[2], kl);
                        store(scalar(RS_TY_PTR), vpay, (int)vl.offsets[3], num(0));
                        Wire dest = frame(l, rt);
                        copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
                        Layout rl = layout(l, rt);
                        unsigned isocc = label(), done = label();
                        branch(OP_BRNZ, cmp(CC_NE, got, num(0)), isocc);
                        tag_store(l, dest, rt, num(vac));
                        put(l, dest, (int)rl.offsets[0], value(vpt, vpay));
                        jump(done);
                        mark(isocc);
                        tag_store(l, dest, rt, num(occ));
                        put(l, dest, (int)rl.offsets[0], value(opt, opay));
                        mark(done);
                        return value(rt, dest);
                    }
                }
                bool is_insert9 = RS_STR_EQ(mn, ml, "insert");
                bool is_get9 = (RS_STR_EQ(mn, ml, "get")) ||
                               (RS_STR_EQ(mn, ml, "get_mut"));
                bool is_index9 = RS_STR_EQ(mn, ml, "index") ||
                                 RS_STR_EQ(mn, ml, "index_mut");
                bool is_contains9 = RS_STR_EQ(mn, ml, "contains_key");
                bool is_remove9 = RS_STR_EQ(mn, ml, "remove");
                bool is_remove_entry9 = RS_STR_EQ(mn, ml, "remove_entry");
                if (is_insert9 && list->count == 2) {
                    if (handle9 == WIRE_NONE) handle9 = num(0);
                    unsigned have9 = label(), made9 = label();
                    branch(OP_BRNZ, cmp(CC_NE, handle9, num(0)), have9);
                    {
                        Wire na9[2] = { num((int64_t)(layout(l, kt9).size ? layout(l, kt9).size : 8)),
                                        num((int64_t)(layout(l, vt9).size ? layout(l, vt9).size : 8)) };
                        handle9 = vec_cfrt_call(l, "cf_map_new", scalar(RS_TY_PTR), na9, 2);
                        lower_map_mark_order(l, csd, kt9, handle9);
                        store(scalar(RS_TY_PTR), a.w, 0, handle9);
                    }
                    mark(have9);
                    (void)made9;
                    /* Reload the map handle after the branch so the
                     * non-zero path does not use the skipped call's wire. */
                    handle9 = load(scalar(RS_TY_PTR), a.w, 0);
                    Value kv9 = typed_expr(l, list->items[0], kt9);
                    Wire kd9, kl9;
                    {
                        Wire stmp9 = frame(l, kt9);
                        put(l, stmp9, 0, kv9);
                        kd9 = stmp9;
                        kl9 = num((int64_t)(layout(l, kt9).size ? layout(l, kt9).size : 8));
                        if (kv9.type.kind == RS_TY_SLICE ||
                            lower_map_key_is_byte_vec(l, kt9) ||
                            (kv9.type.kind == RS_TY_STRUCT && kv9.type.id >= 0 &&
                             (size_t)kv9.type.id < l->mod->struct_count &&
                             lower_struct_is_string_like(&l->mod->structs[kv9.type.id])) ||
                            kt9.kind == RS_TY_SLICE ||
                            (kt9.kind == RS_TY_STRUCT && kt9.id >= 0 &&
                             (size_t)kt9.id < l->mod->struct_count &&
                             lower_struct_is_string_like(&l->mod->structs[kt9.id])) ||
                            (kt9.kind == RS_TY_PTR && kt9.id >= 0 &&
                             (size_t)kt9.id < l->mod->ptr_count &&
                             (l->mod->ptrs[kt9.id].elem_type == RS_TY_U8 ||
                              l->mod->ptrs[kt9.id].elem_type == RS_TY_SLICE ||
                              (l->mod->ptrs[kt9.id].elem_type == RS_TY_STRUCT &&
                               l->mod->ptrs[kt9.id].elem_struct_id >= 0 &&
                               (size_t)l->mod->ptrs[kt9.id].elem_struct_id <
                                   l->mod->struct_count &&
                               lower_struct_is_string_like(
                                   &l->mod->structs[l->mod->ptrs[kt9.id]
                                                       .elem_struct_id]))))) {
                            str_ptr_len(l, list->items[0], kv9, &kd9, &kl9);
                        }
                    }
                    Value vv9;
                    if (vt9.kind == RS_TY_SLICE) {
                        /* &slice values arrive as PTR-to-fat-pair temps;
                         * load the pair explicitly (convert drops hi). */
                        Value raw9 = expression(l, list->items[1]);
                        if (raw9.type.kind == RS_TY_SLICE) {
                            vv9 = raw9;
                            vv9.type = vt9;
                        } else if (raw9.type.kind == RS_TY_PTR) {
                            vv9 = (Value){vt9,
                                          load(scalar(RS_TY_PTR), raw9.w, 0),
                                          load(scalar(RS_TY_USIZE), raw9.w, 8)};
                        } else {
                            vv9 = convert(l, vt9, raw9);
                        }
                    } else {
                        vv9 = typed_expr(l, list->items[1], vt9);
                    }
                    Wire vtmp9 = frame(l, vt9);
                    put(l, vtmp9, 0, vv9);
                    Wire old9 = frame(l, vt9);
                    copy_bytes(old9, WIRE_NONE, layout(l, vt9).size);
                    Wire iargs9[5] = { handle9, kd9, kl9, vtmp9, old9 };
                    Wire had9 = vec_cfrt_call(l, "cf_map_insert", scalar(RS_TY_U64), iargs9, 5);
                    Type rt9 = expr_type(e);
                    if (rt9.kind == RS_TY_ENUM && rt9.id >= 0 &&
                        (size_t)rt9.id < l->mod->enum_count) {
                        const RsEnumDef *ped9 = &l->mod->enums[rt9.id];
                        int sv9 = rs_find_enum_variant(ped9, "Some", 4);
                        int nv9 = rs_find_enum_variant(ped9, "None", 4);
                        Wire dest9 = frame(l, rt9);
                        unsigned some9 = label(), endi9 = label();
                        /* No old value: fall through to the None
                         * tag_store below (some9 label) instead of
                         * skipping it and leaving the tag uninitialized. */
                        branch(OP_BRZ, had9, some9);
                        tag_store(l, dest9, rt9, num(sv9));
                        put(l, dest9, (int)layout(l, rt9).offsets[0],
                            fetch(l, variant_type(&ped9->variants[sv9]), old9, 0));
                        jump(endi9);
                        mark(some9);
                        tag_store(l, dest9, rt9, num(nv9));
                        (void)some9;
                        mark(endi9);
                        return value(rt9, dest9);
                    }
                    return unit();
                }
                if ((is_get9 || is_index9 || is_contains9 || is_remove9 ||
                     is_remove_entry9) && list->count == 1) {
                    Value kv9 = expression(l, list->items[0]);
                    /* HashMap::get(&K): a &scalar key arrives as a
                     * pointer; fetch the pointee so key bytes match
                     * the by-value insert representation. */
                    if (kv9.type.kind == RS_TY_PTR && kv9.type.id >= 0 &&
                        (size_t)kv9.type.id < l->mod->ptr_count &&
                        l->mod->ptrs[kv9.type.id].elem_type >= RS_TY_BOOL &&
                        l->mod->ptrs[kv9.type.id].elem_type <= RS_TY_F64 &&
                        kt9.kind >= RS_TY_BOOL && kt9.kind <= RS_TY_F64) {
                        kv9 = fetch(l, kt9, kv9.w, 0);
                    } else if (kv9.type.kind == RS_TY_SLICE &&
                               kt9.kind == RS_TY_STRUCT) {
                        /* Borrowed byte-slice key for a map keyed by a
                         * Borrow<[u8]> wrapper (e.g. State): compare by the
                         * borrowed bytes directly. */
                    } else if (kv9.type.kind == RS_TY_PTR &&
                               kv9.type.id >= 0 &&
                               (size_t)kv9.type.id < l->mod->ptr_count &&
                               kt9.kind == RS_TY_STRUCT &&
                               ((l->mod->ptrs[kv9.type.id].elem_type ==
                                 RS_TY_STRUCT &&
                                 l->mod->ptrs[kv9.type.id].elem_struct_id ==
                                 kt9.id) ||
                                rs_type_is_unresolved(
                                    l->mod->ptrs[kv9.type.id].elem_type) ||
                                l->mod->ptrs[kv9.type.id].elem_type ==
                                    RS_TY_UNKNOWN)) {
                        /* &String key: load the String frame from the
                         * pointer so byte lookup sees its data/len. */
                        kv9 = fetch(l, kt9, kv9.w, 0);
                    } else if (kv9.type.kind != kt9.kind ||
                               kv9.type.id != kt9.id) {
                        kv9 = convert(l, kt9, kv9);
                    }
                    Wire kd9, kl9;
                    {
                        Wire stmp9 = frame(l, kt9);
                        put(l, stmp9, 0, kv9);
                        kd9 = stmp9;
                        kl9 = num((int64_t)(layout(l, kt9).size ? layout(l, kt9).size : 8));
                        if (kt9.kind == RS_TY_SLICE ||
                            lower_map_key_is_byte_vec(l, kt9) ||
                            (kt9.kind == RS_TY_STRUCT && kt9.id >= 0 &&
                             (size_t)kt9.id < l->mod->struct_count &&
                             lower_struct_is_string_like(&l->mod->structs[kt9.id])) ||
                            (kt9.kind == RS_TY_PTR && kt9.id >= 0 &&
                             (size_t)kt9.id < l->mod->ptr_count &&
                             (l->mod->ptrs[kt9.id].elem_type == RS_TY_U8 ||
                              l->mod->ptrs[kt9.id].elem_type == RS_TY_SLICE ||
                              (l->mod->ptrs[kt9.id].elem_type == RS_TY_STRUCT &&
                               l->mod->ptrs[kt9.id].elem_struct_id >= 0 &&
                               (size_t)l->mod->ptrs[kt9.id].elem_struct_id <
                                   l->mod->struct_count &&
                               lower_struct_is_string_like(
                                   &l->mod->structs[l->mod->ptrs[kt9.id]
                                                       .elem_struct_id]))))) {
                            str_ptr_len(l, list->items[0], kv9, &kd9, &kl9);
                        }
                    }
                    Type rt9 = expr_type(e);
                    if (is_index9) {
                        Wire gargs9[3] = { handle9, kd9, kl9 };
                        Wire got9 = vec_cfrt_call(l, "cf_map_get",
                                                  scalar(RS_TY_PTR), gargs9, 3);
                        return value(rt9, got9);
                    }
                    if (is_contains9) {
                        Wire gargs9[3] = { handle9, kd9, kl9 };
                        Wire found9 = vec_cfrt_call(l, "cf_map_get", scalar(RS_TY_PTR), gargs9, 3);
                        return value(scalar(RS_TY_BOOL), cmp(CC_NE, found9, num(0)));
                    }
                    Wire dest9 = frame(l, rt9);
                    unsigned none9 = label(), endg9 = label();
                    int sv9 = -1, nv9 = -1;
                    const RsEnumDef *ped9 = NULL;
                    if (rt9.kind == RS_TY_ENUM && rt9.id >= 0 &&
                        (size_t)rt9.id < l->mod->enum_count) {
                        ped9 = &l->mod->enums[rt9.id];
                        sv9 = rs_find_enum_variant(ped9, "Some", 4);
                        nv9 = rs_find_enum_variant(ped9, "None", 4);
                    }
                    if (is_remove9 || is_remove_entry9) {
                        Wire out9 = frame(l, vt9);
                        copy_bytes(out9, WIRE_NONE, layout(l, vt9).size);
                        Wire rargs9[4] = { handle9, kd9, kl9, out9 };
                        Wire had9 = vec_cfrt_call(l, "cf_map_remove", scalar(RS_TY_U64), rargs9, 4);
                        unsigned some9 = label();
                        branch(OP_BRZ, had9, none9);
                        tag_store(l, dest9, rt9, num(sv9));
                        if (is_remove_entry9) {
                            Type optpt = variant_type(&ped9->variants[sv9]);
                            const RsTupleDef *ptd = (optpt.kind == RS_TY_TUPLE &&
                                optpt.id >= 0 && (size_t)optpt.id < l->mod->tuple_count)
                                ? &l->mod->tuples[optpt.id] : NULL;
                            if (ptd && ptd->count >= 2) {
                                Layout tl = layout(l, optpt);
                                Wire tf = frame(l, optpt);
                                Type ft0 = tuple_elem_type(ptd, 0);
                                Type ft1 = tuple_elem_type(ptd, 1);
                                put(l, tf, (int)tl.offsets[0],
                                    convert(l, ft0, kv9));
                                put(l, tf, (int)tl.offsets[1],
                                    fetch(l, ft1, out9, 0));
                                put(l, dest9, (int)layout(l, rt9).offsets[0],
                                    value(optpt, tf));
                            }
                        } else {
                            put(l, dest9, (int)layout(l, rt9).offsets[0],
                                fetch(l, variant_type(&ped9->variants[sv9]), out9, 0));
                        }
                        jump(endg9);
                        mark(some9);
                        (void)some9;
                    } else {
                        Wire gargs9[3] = { handle9, kd9, kl9 };
                        Wire got9 = vec_cfrt_call(l, "cf_map_get", scalar(RS_TY_PTR), gargs9, 3);
                        unsigned some9 = label();
                        branch(OP_BRZ, got9, none9);
                        tag_store(l, dest9, rt9, num(sv9));
                        {
                            Type pt9 = variant_type(&ped9->variants[sv9]);
                            put(l, dest9, (int)layout(l, rt9).offsets[0],
                                pt9.kind == RS_TY_PTR
                                    ? value(pt9, got9)
                                    : fetch(l, pt9, got9, 0));
                        }
                        jump(endg9);
                        mark(some9);
                        (void)some9;
                    }
                    mark(none9);
                    tag_store(l, dest9, rt9, num(nv9));
                    mark(endg9);
                    return value(rt9, dest9);
                }
                if (RS_STR_EQ(mn, ml, "len") && !list->count) {
                    Wire largs9[1] = { handle9 };
                    Wire lw9 = vec_cfrt_call(l, "cf_map_len", scalar(RS_TY_USIZE), largs9, 1);
                    return value(scalar(RS_TY_USIZE), lw9);
                }
                if (RS_STR_EQ(mn, ml, "is_empty") && !list->count) {
                    Wire largs9[1] = { handle9 };
                    Wire lw9 = vec_cfrt_call(l, "cf_map_len", scalar(RS_TY_USIZE), largs9, 1);
                    return value(scalar(RS_TY_BOOL), cmp(CC_EQ, lw9, num(0)));
                }
                if (RS_STR_EQ(mn, ml, "clear") && !list->count) {
                    Wire larg9[1] = { handle9 };
                    (void)vec_cfrt_call(l, "cf_map_clear", scalar(RS_TY_VOID), larg9, 1);
                    return unit();
                }
                if ((RS_STR_EQ(mn, ml, "retain") ||
                     RS_STR_EQ(mn, ml, "retain_mut")) && list->count == 1) {
                    RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                    int fid = find_fn_idx(l->mod, list->items[0]);
                    if (fid < 0) return unit();
                    if (handle9 == WIRE_NONE) handle9 = num(0);
                    Wire mlen;
                    {
                        Type mpt[1] = { scalar(RS_TY_PTR) };
                        Wire ma[1] = { handle9 };
                        mlen = call(l, true,
                                    runtime_cfrt_fn(l, "cf_map_len",
                                                    scalar(RS_TY_USIZE), mpt, 1),
                                    scalar(RS_TY_USIZE), ma, 1);
                    }
                    Wire na9[2] = {
                        num((int64_t)(layout(l, kt9).size ? layout(l, kt9).size : 8)),
                        num((int64_t)(layout(l, vt9).size ? layout(l, vt9).size : 8))
                    };
                    Wire newh = vec_cfrt_call(l, "cf_map_new", scalar(RS_TY_PTR), na9, 2);
                    lower_map_mark_order(l, csd, kt9, newh);
                    RsIterDef mdk, mdv;
                    memset(&mdk, 0, sizeof(mdk));
                    memset(&mdv, 0, sizeof(mdv));
                    mdk.item_type = kt9.kind; mdk.item_sid = kt9.id;
                    mdk.state_type = kt9.kind; mdk.state_sid = kt9.id;
                    mdk.base_elem_type = vt9.kind; mdk.base_elem_sid = vt9.id;
                    mdk.map_mode = 1;
                    mdv.item_type = vt9.kind; mdv.item_sid = vt9.id;
                    mdv.state_type = kt9.kind; mdv.state_sid = kt9.id;
                    mdv.base_elem_type = vt9.kind; mdv.base_elem_sid = vt9.id;
                    mdv.map_mode = 2;
                    const RsFn *cfn = &l->mod->fns[fid];
                    size_t ca = cfn->param_count >= cfn->closure_cap_count
                                    ? cfn->param_count - cfn->closure_cap_count : 0;
                    unsigned ca_arg = (unsigned)(ca < 2 ? ca : 2);
                    Binding idx = temporary(l, scalar(RS_TY_USIZE));
                    set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
                    unsigned loop = label(), skip = label(), endloop = label(), done = label();
                    branch(OP_BRZ, handle9, done);
                    mark(loop);
                    branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, mlen), endloop);
                    {
                        Wire kslot = stack_bytes(l, 8, 8);
                        Type kp[3] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                                       scalar(RS_TY_PTR) };
                        Wire ka[3] = { handle9, get(l, idx).w, kslot };
                        Wire kptr = call(l, true,
                                         runtime_cfrt_fn(l, "cf_map_key_at",
                                                         scalar(RS_TY_PTR), kp, 3),
                                         scalar(RS_TY_PTR), ka, 3);
                        Wire klen = load(scalar(RS_TY_USIZE), kslot, 0);
                        Type vp[2] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
                        Wire va[2] = { handle9, get(l, idx).w };
                        Wire vptr = call(l, true,
                                         runtime_cfrt_fn(l, "cf_map_val_at",
                                                         scalar(RS_TY_PTR), vp, 2),
                                         scalar(RS_TY_PTR), va, 2);
                        Value kv = iter_map_entry_value(l, &mdk, handle9, get(l, idx).w);
                        Value vv = iter_map_entry_value(l, &mdv, handle9, get(l, idx).w);
                        kv = convert(l, kt9, kv);
                        vv = convert(l, vt9, vv);
                        Wire argv[MAX_CALL_ARGS];
                        unsigned an = 0;
                        if (ca_arg > 0) {
                            Type p0 = param_type(&cfn->params[0]);
                            if (pair(p0) && kt9.kind == RS_TY_SLICE) {
                                argv[an++] = kv.w;
                                argv[an++] = kv.hi;
                            } else {
                                Wire kf = frame(l, kt9);
                                put(l, kf, 0, kv);
                                argv[an++] = kf;
                                if (pair(p0)) argv[an++] = num(0);
                            }
                        }
                        if (ca_arg > 1) {
                            Type p1 = param_type(&cfn->params[1]);
                            if (pair(p1) && vt9.kind == RS_TY_SLICE) {
                                argv[an++] = vv.w;
                                argv[an++] = vv.hi;
                            } else {
                                Wire vf = frame(l, vt9);
                                put(l, vf, 0, vv);
                                argv[an++] = vf;
                                if (pair(p1)) argv[an++] = num(0);
                            }
                        }
                        Wire keep = call_fn_value(l, fid, scalar(RS_TY_BOOL),
                                                  argv, an).w;
                        branch(OP_BRZ, keep, skip);
                        Wire iargs[5] = { newh, kptr, klen, vptr, num(0) };
                        (void)vec_cfrt_call(l, "cf_map_insert",
                                            scalar(RS_TY_U64), iargs, 5);
                        mark(skip);
                    }
                    set(l, idx, value(scalar(RS_TY_USIZE),
                                      op2(OP_ADD, get(l, idx).w, num(1))));
                    jump(loop);
                    mark(endloop);
                    store(scalar(RS_TY_PTR), a.w, 0, newh);
                    mark(done);
                    return unit();
                }
            }
            if (map_container && list->count == 0 &&
                rs_is_map_iter_method(mn, ml)) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Type rt = expr_type(e);
                if (record(l, rt)) {
                    Wire dest = frame(l, rt);
                    copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
                    Wire handle = load(scalar(RS_TY_PTR), a.w, 0);
                    Wire ma[1] = { handle };
                    Wire ml = vec_cfrt_call(l, "cf_map_len",
                                            scalar(RS_TY_USIZE), ma, 1);
                    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
                    store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, handle);
                    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, ml);
                    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
                    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_MBASE), 0, num(0));
                    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_MEND), 0, ml);
                    int idef = (rt.id >= 0 &&
                                (size_t)rt.id < l->mod->struct_count &&
                                l->mod->structs[rt.id].iter_def > 0)
                                   ? l->mod->structs[rt.id].iter_def - 1 : -1;
                    if (idef >= 0)
                        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
                              num((uint64_t)idef + 1));
                    return value(rt, dest);
                }
                return value(rt, num(0));
            }
            if (map_container && RS_STR_EQ(mn, ml, "entry") &&
                list->count == 1) {
                Type rt = expr_type(e);
                if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                    (size_t)rt.id < l->mod->enum_count) {
                    const RsEnumDef *ed = &l->mod->enums[rt.id];
                    int vid = rs_find_enum_variant(ed, "Occupied", 8);
                    if (vid < 0) vid = 0;
                    Wire dest = frame(l, rt);
                    copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
                    tag_store(l, dest, rt, num(vid));
                    return value(rt, dest);
                }
            }
            if (list->count == 1 &&
                e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
                (size_t)e->struct_id < l->mod->struct_count &&
                l->mod->structs[e->struct_id].iter_def > 0 &&
                l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1].kind ==
                    RS_ITER_CHUNK) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Wire vh = load(scalar(RS_TY_PTR), a.w, 0);
                Wire data = vec_data_of(l, vh);
                Wire vlen = vec_len_of(l, vh);
                return lower_chunk_iter_from(l, e, data, vlen, list->items[0]);
            }
            if (((RS_STR_EQ(mn, ml, "binary_search") &&
                  list->count == 1) ||
                 (RS_STR_EQ(mn, ml, "binary_search_by") &&
                  list->count == 1) ||
                 (RS_STR_EQ(mn, ml, "binary_search_by_key") &&
                  list->count == 2))) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return default_value(l, expr_type(e));
            }
            if (RS_STR_EQ(mn, ml, "into_boxed_slice") &&
                list->count == 0) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Type rt = expr_type(e);
                Wire dest = frame(l, rt);
                Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
                store(scalar(RS_TY_PTR), dest, 0, ptr);
                return value(rt, dest);
            }
            if (RS_STR_EQ(mn, ml, "to_vec") &&
                list->count == 0) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Type rt = expr_type(e);
                Wire dest = frame(l, rt);
                Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
                store(scalar(RS_TY_PTR), dest, 0, ptr);
                return value(rt, dest);
            }
            if (RS_STR_EQ(mn, ml, "into_boxed_str") &&
                list->count == 0) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Type rt = expr_type(e);
                Wire dest = frame(l, rt);
                Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
                store(scalar(RS_TY_PTR), dest, 0, ptr);
                return value(rt, dest);
            }
            if (list->count == 1 &&
                ((RS_STR_EQ(mn, ml, "remove")) ||
                 (RS_STR_EQ(mn, ml, "swap_remove")))) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Type rt = expr_type(e);
                if (record(l, rt)) {
                    Wire zd = frame(l, rt);
                    copy_bytes(zd, WIRE_NONE, layout(l, rt).size);
                    return value(rt, zd);
                }
                return default_value(l, rt);
            }
            if (RS_STR_EQ(mn, ml, "swap") && list->count == 2 &&

                (lower_container_name_starts(csd->name, csd->name_len, "Vec") ||

                 lower_container_name_starts(csd->name, csd->name_len, "VecDeque")) &&

                csd->template_arg_count >= 1 &&

                !rs_type_is_unresolved(csd->template_args[0])) {

                Type et = type(csd->template_args[0], csd->template_arg_sids[0]);

                Wire vh = load(scalar(RS_TY_PTR), a.w, 0);

                Wire ptr = vec_data_of(l, vh);

                Wire i1 = typed_expr(l, list->items[0], scalar(RS_TY_USIZE)).w;

                Wire i2 = typed_expr(l, list->items[1], scalar(RS_TY_USIZE)).w;

                Wire a1 = indexed(l, ptr, et, i1);

                Wire a2 = indexed(l, ptr, et, i2);

                Value t1 = fetch(l, et, a1, 0);

                Value t2 = fetch(l, et, a2, 0);


                put(l, a1, 0, t2);


                put(l, a2, 0, t1);

                return unit();

            }


            if (lower_struct_is_string_like(csd) &&
                RS_STR_EQ(mn, ml, "push_str") && list->count == 1) {
                /* Real append against the stored length (realloc may
                 * move the buffer; keep it NUL-terminated for %s). */
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Value arg9 = expression(l, list->items[0]);
                Wire adata9, alen9;
                str_ptr_len(l, list->items[0], arg9, &adata9, &alen9);
                string_append_bytes(l, a, adata9, alen9);
                return unit();
            }
            if (lower_container_name_starts(csd->name, csd->name_len, "OsString") &&
                RS_STR_EQ(mn, ml, "push") && list->count == 1) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Value arg9 = expression(l, list->items[0]);
                Wire adata9, alen9;
                str_ptr_len(l, list->items[0], arg9, &adata9, &alen9);
                string_append_bytes(l, a, adata9, alen9);
                return unit();
            }
            if (lower_struct_is_string_like(csd) &&
                RS_STR_EQ(mn, ml, "push") && list->count == 1) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Value cv = expression(l, list->items[0]);
                Wire cp = convert(l, scalar(RS_TY_U32), cv).w;
                Wire buf = stack_bytes(l, 4, 1);
                Binding n = temporary(l, scalar(RS_TY_USIZE));
                unsigned two = label(), three = label(), four = label(), done = label();
                branch(OP_BRZ, cmp(CC_LT, cp, num(0x80)), two);
                store(scalar(RS_TY_U8), buf, 0, cp);
                set(l, n, value(scalar(RS_TY_USIZE), num(1)));
                jump(done);
                mark(two);
                branch(OP_BRZ, cmp(CC_LT, cp, num(0x800)), three);
                store(scalar(RS_TY_U8), buf, 0,
                      op2(OP_OR, num(0xC0), shift(OP_LSR_IMM, cp, 6)));
                store(scalar(RS_TY_U8), buf, 1,
                      op2(OP_OR, num(0x80), op2(OP_AND, cp, num(0x3F))));
                set(l, n, value(scalar(RS_TY_USIZE), num(2)));
                jump(done);
                mark(three);
                branch(OP_BRZ, cmp(CC_LT, cp, num(0x10000)), four);
                store(scalar(RS_TY_U8), buf, 0,
                      op2(OP_OR, num(0xE0), shift(OP_LSR_IMM, cp, 12)));
                store(scalar(RS_TY_U8), buf, 1,
                      op2(OP_OR, num(0x80),
                          op2(OP_AND, shift(OP_LSR_IMM, cp, 6), num(0x3F))));
                store(scalar(RS_TY_U8), buf, 2,
                      op2(OP_OR, num(0x80), op2(OP_AND, cp, num(0x3F))));
                set(l, n, value(scalar(RS_TY_USIZE), num(3)));
                jump(done);
                mark(four);
                store(scalar(RS_TY_U8), buf, 0,
                      op2(OP_OR, num(0xF0), shift(OP_LSR_IMM, cp, 18)));
                store(scalar(RS_TY_U8), buf, 1,
                      op2(OP_OR, num(0x80),
                          op2(OP_AND, shift(OP_LSR_IMM, cp, 12), num(0x3F))));
                store(scalar(RS_TY_U8), buf, 2,
                      op2(OP_OR, num(0x80),
                          op2(OP_AND, shift(OP_LSR_IMM, cp, 6), num(0x3F))));
                store(scalar(RS_TY_U8), buf, 3,
                      op2(OP_OR, num(0x80), op2(OP_AND, cp, num(0x3F))));
                set(l, n, value(scalar(RS_TY_USIZE), num(4)));
                mark(done);
                string_append_bytes(l, a, buf, get(l, n).w);
                return unit();
            }
            if ((RS_STR_EQ(mn, ml, "push")) ||
                (RS_STR_EQ(mn, ml, "push_back")) ||
                (RS_STR_EQ(mn, ml, "push_front")) ||
                (RS_STR_EQ(mn, ml, "clear")) ||
                (RS_STR_EQ(mn, ml, "insert")) ||
                (RS_STR_EQ(mn, ml, "retain")) ||
                (RS_STR_EQ(mn, ml, "retain_mut")) ||
                (RS_STR_EQ(mn, ml, "reserve")) ||
                (RS_STR_EQ(mn, ml, "truncate")) ||
                (RS_STR_EQ(mn, ml, "resize")) ||
                (RS_STR_EQ(mn, ml, "reverse")) ||
                (RS_STR_EQ(mn, ml, "sort")) ||
                (RS_STR_EQ(mn, ml, "push_str"))) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return unit();
            }
            if ((RS_STR_EQ(mn, ml, "pop")) ||
                (RS_STR_EQ(mn, ml, "pop_back")) ||
                (RS_STR_EQ(mn, ml, "pop_front")) ||
                (RS_STR_EQ(mn, ml, "first")) ||
                (RS_STR_EQ(mn, ml, "last")) ||
                (RS_STR_EQ(mn, ml, "get")) ||
                (RS_STR_EQ(mn, ml, "get_mut")) ||
                (RS_STR_EQ(mn, ml, "get_unchecked")) ||
                (RS_STR_EQ(mn, ml, "get_unchecked_mut")) ||
                (RS_STR_EQ(mn, ml, "first_mut")) ||
                (RS_STR_EQ(mn, ml, "last_mut")) ||
                (RS_STR_EQ(mn, ml, "split_last")) ||
                (RS_STR_EQ(mn, ml, "split_first")) ||
                (RS_STR_EQ(mn, ml, "split_last_mut")) ||
                (RS_STR_EQ(mn, ml, "split_first_mut"))) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return default_value(l, expr_type(e));
            }
            if ((RS_STR_EQ(mn, ml, "len")) ||
                (RS_STR_EQ(mn, ml, "count")) ||
                (RS_STR_EQ(mn, ml, "capacity"))) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                if (lower_struct_is_string_like(csd) &&
                    ml == 3) {
                    Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
                    Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
                    return value(scalar(RS_TY_USIZE), len);
                }
                return value(scalar(RS_TY_USIZE), num(0));
            }
            if (RS_STR_EQ(mn, ml, "is_empty")) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                if (lower_struct_is_string_like(csd)) {
                    Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
                    Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
                    return value(scalar(RS_TY_BOOL), cmp(CC_EQ, len, num(0)));
                }
                return value(scalar(RS_TY_BOOL), num(1));
            }
            if (lower_struct_is_string_like(csd) && !list->count &&
                (RS_STR_EQ(mn, ml, "exists") || RS_STR_EQ(mn, ml, "is_file") ||
                 RS_STR_EQ(mn, ml, "is_dir"))) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
                Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
                int kind = RS_STR_EQ(mn, ml, "is_file") ? 1 :
                           RS_STR_EQ(mn, ml, "is_dir") ? 2 : 0;
                Type p[3] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                              scalar(RS_TY_I32) };
                Wire aa[3] = { ptr, len, num(kind) };
                Wire ex = call(l, true,
                               runtime_cfrt_fn(l, "cf_rust_path_exists",
                                               scalar(RS_TY_I32), p, 3),
                               scalar(RS_TY_I32), aa, 3);
                return value(scalar(RS_TY_BOOL), cmp(CC_NE, ex, num(0)));
            }
            if (RS_STR_EQ(mn, ml, "to_mut") && !list->count &&
                lower_struct_is_string_like(csd)) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return a;
            }
            if (lower_struct_is_string_like(csd) && !list->count &&
                RS_STR_EQ(mn, ml, "as_os_str")) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
                Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
                Type rt = expr_type(e);
                return (Value){rt, ptr, len};
            }
            if (lower_struct_is_string_like(csd) && !list->count &&
                RS_STR_EQ(mn, ml, "to_str")) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
                Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
                Type rt = expr_type(e);
                if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                    (size_t)rt.id < l->mod->enum_count) {
                    const RsEnumDef *red = &l->mod->enums[rt.id];
                    int sv = rs_find_enum_variant(red, "Some", 4);
                    int nv = rs_find_enum_variant(red, "None", 4);
                    Wire dest = frame(l, rt);
                    Layout rl = layout(l, rt);
                    tag_store(l, dest, rt, num(sv));
                    Type pt = variant_type(&red->variants[sv]);
                    put(l, dest, (int)rl.offsets[0], (Value){pt, ptr, len});
                    (void)nv;
                    return value(rt, dest);
                }
                return (Value){rt, ptr, len};
            }
            if (RS_STR_EQ(mn, ml, "clone") && !list->count) {
                if (lower_struct_is_string_like(csd)) {
                    Type rt = expr_type(e);
                    Wire dest = frame(l, rt);
                    copy_bytes(dest, a.w, layout(l, a.type).size);
                    return value(rt, dest);
                }
                return a;
            }
            if ((RS_STR_EQ(mn, ml, "iter")) ||
                (RS_STR_EQ(mn, ml, "iter_mut")) ||
                (RS_STR_EQ(mn, ml, "into_iter")) ||
                (RS_STR_EQ(mn, ml, "as_slice")) ||
                (RS_STR_EQ(mn, ml, "as_slice_mut")) ||
                (RS_STR_EQ(mn, ml, "as_mut_slice")) ||
                (RS_STR_EQ(mn, ml, "as_ref")) ||
                (RS_STR_EQ(mn, ml, "as_mut")) ||
                (RS_STR_EQ(mn, ml, "as_ptr")) ||
                (RS_STR_EQ(mn, ml, "as_mut_ptr")) ||
                (RS_STR_EQ(mn, ml, "split_at")) ||
                (RS_STR_EQ(mn, ml, "split_at_mut")) ||
                (RS_STR_EQ(mn, ml, "drain"))) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return default_value(l, expr_type(e));
            }
        }
    }
    return lower_receiver_method(l, e, a, args);
}

static Value lower_receiver_method(Lower *l, const RsExpr *e, Value a, Value *args) {
    const RsExprList *list = &e->u.method_call.args;
    /* Method call on a thin pointer to a primitive (`&T` receiver):
     * autoderef to the pointee value so numeric/string intercepts
     * below see the scalar, instead of the pointer fallback
     * returning a default. Pointer-specific methods keep the
     * pointer. */
    bool ptr_scalar_deref9 = false;

    if (!list->count && a.type.kind == RS_TY_PTR && a.hi == WIRE_NONE &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "as_ptr") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_mut_ptr")))
        return value(expr_type(e), a.w);

    const char *sc_mn9 = e->u.method_call.name;
    size_t sc_ml9 = e->u.method_call.name_len;
    bool ptr_intrinsic9 =
        named(sc_mn9, sc_ml9, "cast") || named(sc_mn9, sc_ml9, "cast_mut") ||
        named(sc_mn9, sc_ml9, "cast_const") || named(sc_mn9, sc_ml9, "add") ||
        named(sc_mn9, sc_ml9, "sub") || named(sc_mn9, sc_ml9, "offset") ||
        named(sc_mn9, sc_ml9, "wrapping_add") ||
        named(sc_mn9, sc_ml9, "wrapping_sub") ||
        named(sc_mn9, sc_ml9, "wrapping_offset") ||
        named(sc_mn9, sc_ml9, "byte_add") || named(sc_mn9, sc_ml9, "byte_sub") ||
        named(sc_mn9, sc_ml9, "byte_offset") ||
        named(sc_mn9, sc_ml9, "byte_offset_from") ||
        named(sc_mn9, sc_ml9, "offset_from") ||
        named(sc_mn9, sc_ml9, "align_offset") ||
        named(sc_mn9, sc_ml9, "with_addr") || named(sc_mn9, sc_ml9, "map_addr") ||
        named(sc_mn9, sc_ml9, "read") || named(sc_mn9, sc_ml9, "read_unaligned") ||
        named(sc_mn9, sc_ml9, "read_volatile") ||
        named(sc_mn9, sc_ml9, "write") || named(sc_mn9, sc_ml9, "write_unaligned") ||
        named(sc_mn9, sc_ml9, "write_volatile") ||
        named(sc_mn9, sc_ml9, "copy_to") || named(sc_mn9, sc_ml9, "copy_from") ||
        named(sc_mn9, sc_ml9, "copy_to_nonoverlapping") ||
        named(sc_mn9, sc_ml9, "copy_from_nonoverlapping") ||
        named(sc_mn9, sc_ml9, "swap") || named(sc_mn9, sc_ml9, "drop_in_place") ||
        named(sc_mn9, sc_ml9, "as_ptr") || named(sc_mn9, sc_ml9, "as_mut_ptr");
    if (!list->count && a.type.kind == RS_TY_PTR && a.hi == WIRE_NONE &&
        a.type.id >= 0 && (size_t)a.type.id < l->mod->ptr_count &&
        !l->mod->ptrs[a.type.id].is_raw &&
        !ptr_intrinsic9 &&
        !named(sc_mn9, sc_ml9, "clone") &&
        !named(sc_mn9, sc_ml9, "as_ref") &&
        !named(sc_mn9, sc_ml9, "as_mut") &&
        !named(sc_mn9, sc_ml9, "is_null") &&
        !named(sc_mn9, sc_ml9, "addr") &&
        !named(sc_mn9, sc_ml9, "expose_provenance") &&
        !named(sc_mn9, sc_ml9, "is_aligned")) {
        Type et9 = element(l, a.type);

        if (et9.kind >= RS_TY_BOOL && et9.kind <= RS_TY_F64) {
            a = fetch(l, et9, a.w, 0);
            ptr_scalar_deref9 = true;
        }
    }

    if (a.type.kind == RS_TY_PTR && !ptr_scalar_deref9) {
        const char *pmn = e->u.method_call.name;
        size_t pml = e->u.method_call.name_len;
        if (!list->count &&
            (named(pmn, pml, "as_str") || named(pmn, pml, "as_bytes")) &&
            a.type.id >= 0 && (size_t)a.type.id < l->mod->ptr_count &&
            l->mod->ptrs[a.type.id].elem_type == RS_TY_STRUCT &&
            l->mod->ptrs[a.type.id].elem_struct_id >= 0 &&
            (size_t)l->mod->ptrs[a.type.id].elem_struct_id < l->mod->struct_count &&
            lower_container_name_starts(
                l->mod->structs[l->mod->ptrs[a.type.id].elem_struct_id].name,
                l->mod->structs[l->mod->ptrs[a.type.id].elem_struct_id].name_len,
                "String")) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            Type rt = expr_type(e);
            Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
            Wire len = load(scalar(RS_TY_USIZE), a.w, 8);
            return (Value){rt, ptr, len};
        }
        if (!list->count && named(pmn, pml, "clone")) {
            Type et = expr_type(e);
            if (rs_type_is_unresolved(et.kind) &&
                a.type.id >= 0 &&
                (size_t)a.type.id < l->mod->ptr_count) {
                /* Clone return type is often INFER inside generic /
                 * closure copies; the pointee type is the clone type. */
                const RsPtrDef *pd9 = &l->mod->ptrs[a.type.id];
                et = type(pd9->elem_type, pd9->elem_struct_id);
                et.elem = pd9->elem_type;
                et.elem_id = pd9->elem_struct_id;
                et.len = pd9->arr_len;
            }
            if (rs_type_is_unresolved(et.kind) || et.kind == RS_TY_VOID)
                return default_value(l, et);
            if (et.kind == RS_TY_PTR)
                return value(et, a.w);
            if (!record(l, et) && !pair(et))
                return fetch(l, et, a.w, 0);
            Layout el = layout(l, et);
            Wire dest = frame(l, et);
            copy_bytes(dest, a.w, el.size);
            return value(et, dest);
        }
        if (named(pmn, pml, "store") || named(pmn, pml, "set"))
            return unit();
        if (named(pmn, pml, "load") || named(pmn, pml, "swap") ||
            named(pmn, pml, "get_mut")) {
            Type et = expr_type(e);
            if (et.kind == RS_TY_PTR) return value(et, a.w);
        }
        if (!list->count && (named(pmn, pml, "as_ref") ||
                             named(pmn, pml, "as_mut"))) {
            Type rt = expr_type(e);
            if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                (size_t)rt.id < l->mod->enum_count) {
                const RsEnumDef *red = &l->mod->enums[rt.id];
                int some = rs_find_enum_variant(red, "Some", 4);
                int none = rs_find_enum_variant(red, "None", 4);
                if (some >= 0 && none >= 0) {
                    Wire dest = frame(l, rt);
                    copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
                    Wire nz = cmp(CC_NE, a.w, num(0));
                    unsigned have = label(), done = label();
                    branch(OP_BRNZ, nz, have);
                    tag_store(l, dest, rt, num(none));
                    jump(done);
                    mark(have);
                    tag_store(l, dest, rt, num(some));
                    if (red->variants[some].has_payload) {
                        Type pt = variant_type(&red->variants[some]);
                        put(l, dest, (int)layout(l, rt).offsets[0],
                            value(pt, a.w));
                    }
                    mark(done);
                    return value(rt, dest);
                }
            }
            return default_value(l, rt);
        }
        if (named(pmn, pml, "take") || named(pmn, pml, "get") ||
            named(pmn, pml, "replace") || named(pmn, pml, "into_inner")) {
            return default_value(l, expr_type(e));
        }
        if (!list->count) {
            Type et = expr_type(e);
            if (et.kind == RS_TY_PTR && et.id == a.type.id) return a;
            if (et.kind == RS_TY_PTR) return value(et, a.w);
            if (named(pmn, pml, "is_null"))
                return value(scalar(RS_TY_BOOL), cmp(CC_EQ, a.w, num(0)));
            if (named(pmn, pml, "addr") || named(pmn, pml, "expose_provenance"))
                return convert(l, scalar(RS_TY_USIZE), a);
            if (named(pmn, pml, "is_aligned")) {
                Type el = element(l, a.type);
                Layout lel = layout(l, el);
                unsigned align = lel.align ? lel.align : 1;
                return value(scalar(RS_TY_BOOL),
                             cmp(CC_EQ, op2(OP_AND, a.w, num((int64_t)align - 1)),
                                 num(0)));
            }
            return default_value(l, et);
        }
        bool ptr_arith =
            ((RS_STR_EQ(pmn, pml, "add") ||
                          RS_STR_EQ(pmn, pml, "sub"))) ||
            (RS_STR_EQ(pmn, pml, "offset")) ||
            ((RS_STR_EQ(pmn, pml, "wrapping_add") ||
                           RS_STR_EQ(pmn, pml, "wrapping_sub"))) ||
            (RS_STR_EQ(pmn, pml, "wrapping_offset"));
        if (ptr_arith) {
            Type el = element(l, a.type);
            /* A pointer to an array keeps no length in the pointer type; take
             * it from the borrowed place so `.add(n)` strides whole arrays. */
            const RsExpr *recv = e->u.method_call.receiver;
            if (recv && recv->kind == RS_EXPR_BORROW && recv->u.borrow.expr &&
                recv->u.borrow.expr->type == RS_TY_ARRAY)
                el = expr_type(recv->u.borrow.expr);
            if (rs_type_is_unresolved(el.kind)) el = scalar(RS_TY_U8);
            return value(a.type, indexed(l, a.w, el, args[0].w));
        }
        if (RS_STR_EQ(pmn, pml, "byte_offset_from") &&
            list->count == 1)
            return value(scalar(RS_TY_ISIZE),
                         op2(OP_SUB, a.w, args[0].w));
        return default_value(l, expr_type(e));
    }    if (a.type.kind == RS_TY_ARRAY && list->count == 0 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "as_slice") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_slice_mut")))
        return (Value){expr_type(e), a.w, num(a.type.len)};
    if (a.type.kind == RS_TY_ARRAY && list->count == 0 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "as_ptr") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_mut_ptr")))
        return value(expr_type(e), a.w);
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
    if (a.type.kind == RS_TY_SLICE && element(l, a.type).kind == RS_TY_U8 &&
        list->count == 1 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "contains") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "starts_with") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "ends_with"))) {
        Value needle9 = args[0];
        Type nt9 = needle9.type;

        bool slice_needle9 =
            (nt9.kind == RS_TY_SLICE && element(l, nt9).kind == RS_TY_U8) ||
            (nt9.kind == RS_TY_PTR && nt9.id >= 0 &&
             (size_t)nt9.id < l->mod->ptr_count &&
             l->mod->ptrs[nt9.id].elem_type == RS_TY_U8) ||
            (nt9.kind == RS_TY_ARRAY && nt9.len > 0 &&
             element(l, nt9).kind == RS_TY_U8) ||
            (nt9.kind == RS_TY_CHAR && a.type.id >= 0 &&
             (size_t)a.type.id < l->mod->slice_count &&
             l->mod->slices[a.type.id].is_str);

        if (slice_needle9) {
            Wire nd9, nl9;

            str_pattern_bytes(l, list->items[0], needle9, &nd9, &nl9);
            int smode9 = named(e->u.method_call.name, e->u.method_call.name_len,
                               "starts_with") ? 1 :
                         named(e->u.method_call.name, e->u.method_call.name_len,
                               "ends_with") ? 2 : 0;
            return str_search9(l, a.w, a.hi != WIRE_NONE ? a.hi : num(0), nd9, nl9, smode9);
        }
    }

    if ((a.type.kind == RS_TY_SLICE || a.type.kind == RS_TY_ARRAY) &&
        list->count == 1 &&
        RS_STR_EQ(e->u.method_call.name, e->u.method_call.name_len, "binary_search"))
        return default_value(l, expr_type(e));
    if ((a.type.kind == RS_TY_SLICE || a.type.kind == RS_TY_ARRAY) &&
        list->count == 2 &&
        RS_STR_EQ(e->u.method_call.name, e->u.method_call.name_len, "binary_search_by_key")) {
        int fid = find_fn_idx(l->mod, list->items[1]);
        if (fid >= 0) {
            const RsFn *cf = &l->mod->fns[fid];
            Type el = element(l, a.type);
            Wire base = a.w;
            Wire count = a.type.kind == RS_TY_SLICE ? a.hi : num(a.type.len);
            Type rt = expr_type(e);
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int ok_v = rs_find_enum_variant(red, "Ok", 2);
            int err_v = rs_find_enum_variant(red, "Err", 3);
            if (ok_v < 0) ok_v = 0;
            if (err_v < 0) err_v = ok_v;
            Type key_type = type(cf->ret_type, cf->ret_struct_id);
            Value keyval = typed_expr(l, list->items[0], key_type);
            Binding res = temporary(l, rt);
            Wire init = frame(l, rt);
            tag_store(l, init, rt, num(err_v));
            put(l, init, layout(l, rt).offsets[0],
                value(scalar(RS_TY_USIZE), count));
            set(l, res, value(rt, init));
            Binding idx = temporary(l, scalar(RS_TY_USIZE));
            set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
            unsigned loop = label(), done = label(), next = label();
            mark(loop);
            branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, count), done);
            Wire i = get(l, idx).w;
            Value item = fetch(l, el, indexed(l, base, el, i), 0);
            Wire argv[MAX_CALL_ARGS];
            unsigned n = 0;
            size_t call_arity = cf->param_count >= cf->closure_cap_count
                                    ? cf->param_count - cf->closure_cap_count : 0;
            iter_append_item_args(l, item, cf, 0, call_arity, argv, &n);
            Value key = call_fn_value(l, fid, key_type, argv, n);
            Wire eq = binary(l, RS_BIN_EQ, key, keyval).w;
            branch(OP_BRZ, eq, next);
            {
                Wire ok = frame(l, rt);
                tag_store(l, ok, rt, num(ok_v));
                put(l, ok, layout(l, rt).offsets[0],
                    value(scalar(RS_TY_USIZE), i));
                set(l, res, value(rt, ok));
            }
            jump(done);
            mark(next);
            set(l, idx, value(scalar(RS_TY_USIZE), op2(OP_ADD, i, num(1))));
            jump(loop);
            mark(done);
            return get(l, res);
        }
    }
    if ((a.type.kind == RS_TY_SLICE || a.type.kind == RS_TY_ARRAY) &&
        list->count == 1) {
        const char *mn = e->u.method_call.name;
        size_t ml = e->u.method_call.name_len;
        if (RS_STR_EQ(mn, ml, "binary_search_by")) {
            int fid = find_fn_idx(l->mod, list->items[0]);
            if (fid >= 0) {
                const RsFn *cf = &l->mod->fns[fid];
                Type el = element(l, a.type);
                Wire base = a.w;
                Wire count = a.type.kind == RS_TY_SLICE ? a.hi : num(a.type.len);
                Type rt = expr_type(e);
                const RsEnumDef *red = &l->mod->enums[rt.id];
                int ok_v = rs_find_enum_variant(red, "Ok", 2);
                int err_v = rs_find_enum_variant(red, "Err", 3);
                if (ok_v < 0) ok_v = 0;
                if (err_v < 0) err_v = ok_v;
                Binding res = temporary(l, rt);
                Wire init = frame(l, rt);
                tag_store(l, init, rt, num(err_v));
                put(l, init, layout(l, rt).offsets[0],
                    value(scalar(RS_TY_USIZE), count));
                set(l, res, value(rt, init));
                Binding idx = temporary(l, scalar(RS_TY_USIZE));
                set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
                unsigned loop = label(), done = label(), next = label();
                mark(loop);
                branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, count), done);
                Wire i = get(l, idx).w;
                Value item = fetch(l, el, indexed(l, base, el, i), 0);
                Wire argv[MAX_CALL_ARGS];
                unsigned n = 0;
                size_t call_arity = cf->param_count >= cf->closure_cap_count
                                        ? cf->param_count - cf->closure_cap_count : 0;
                iter_append_item_args(l, item, cf, 0, call_arity, argv, &n);
                Value ord = call_fn_value(l, fid,
                                          type(cf->ret_type, cf->ret_struct_id),
                                          argv, n);
                bool equal_found = false;
                if (ord.type.kind == RS_TY_ENUM && ord.type.id >= 0 &&
                    (size_t)ord.type.id < l->mod->enum_count) {
                    const RsEnumDef *oed = &l->mod->enums[ord.type.id];
                    int eq_v = rs_find_enum_variant(oed, "Equal", 5);
                    if (eq_v >= 0) {
                        branch(OP_BRNZ, cmp(CC_EQ, tag(l, ord), num(eq_v)), next);
                        equal_found = true;
                    }
                }
                if (!equal_found)
                    branch(OP_BRNZ, num(0), next);
                {
                    Wire ok = frame(l, rt);
                    tag_store(l, ok, rt, num(ok_v));
                    put(l, ok, layout(l, rt).offsets[0],
                        value(scalar(RS_TY_USIZE), i));
                    set(l, res, value(rt, ok));
                }
                jump(done);
                mark(next);
                set(l, idx, value(scalar(RS_TY_USIZE),
                                  op2(OP_ADD, i, num(1))));
                jump(loop);
                mark(done);
                return get(l, res);
            }
        }
        bool is_rpos = RS_STR_EQ(mn, ml, "rposition");
        bool is_pos = RS_STR_EQ(mn, ml, "position");
        bool is_any = RS_STR_EQ(mn, ml, "any");
        bool is_all = RS_STR_EQ(mn, ml, "all");
        bool is_for_each = RS_STR_EQ(mn, ml, "for_each");
        if (is_rpos || is_pos || is_any || is_all || is_for_each) {
            int fid = find_fn_idx(l->mod, list->items[0]);
            if (fid >= 0) {
                Type el = element(l, a.type);
                Wire base = a.w;
                Wire count = a.type.kind == RS_TY_SLICE ? a.hi : num(a.type.len);
                if (is_for_each) {
                    Binding idx = temporary(l, scalar(RS_TY_USIZE));
                    set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
                    unsigned loop = label(), done = label();
                    mark(loop);
                    branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, count), done);
                    Wire i = get(l, idx).w;
                    Value item = fetch(l, el, indexed(l, base, el, i), 0);
                    Wire argv[2];
                    unsigned n = 0;
                    argv[n++] = item.w;
                    if (pair(el)) argv[n++] = item.hi;
                    (void)call_fn_value(l, fid, scalar(RS_TY_VOID), argv, n);
                    set(l, idx, value(scalar(RS_TY_USIZE),
                                      op2(OP_ADD, i, num(1))));
                    jump(loop);
                    mark(done);
                    return unit();
                }
                if (is_any || is_all) {
                    Binding res = temporary(l, scalar(RS_TY_BOOL));
                    set(l, res, value(scalar(RS_TY_BOOL), num(is_all ? 1 : 0)));
                    Binding idx = temporary(l, scalar(RS_TY_USIZE));
                    set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
                    unsigned loop = label(), done = label();
                    mark(loop);
                    branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, count), done);
                    Wire i = get(l, idx).w;
                    Value item = fetch(l, el, indexed(l, base, el, i), 0);
                    Wire argv[2];
                    unsigned n = 0;
                    argv[n++] = item.w;
                    if (pair(el)) argv[n++] = item.hi;
                    Wire pred = call_fn_value(l, fid, scalar(RS_TY_BOOL),
                                              argv, n).w;
                    if (is_any) {
                        set(l, res, value(scalar(RS_TY_BOOL), pred));
                        branch(OP_BRNZ, pred, done);
                    } else {
                        set(l, res, value(scalar(RS_TY_BOOL),
                                          op1(OP_LNOT, pred)));
                        branch(OP_BRZ, pred, done);
                    }
                    set(l, idx, value(scalar(RS_TY_USIZE),
                                      op2(OP_ADD, i, num(1))));
                    jump(loop);
                    mark(done);
                    return get(l, res);
                }
                Type rt = expr_type(e);
                Binding res = temporary(l, rt);
                Wire dest = frame(l, rt);
                const RsEnumDef *red = &l->mod->enums[rt.id];
                int none_v = rs_find_enum_variant(red, "None", 4);
                int some_v = rs_find_enum_variant(red, "Some", 4);
                tag_store(l, dest, rt, num(none_v));
                set(l, res, value(rt, dest));
                Binding idx = temporary(l, scalar(RS_TY_USIZE));
                set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
                unsigned loop = label(), done = label(), next = label();
                mark(loop);
                branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, count), done);
                Wire i = get(l, idx).w;
                Value item = fetch(l, el, indexed(l, base, el, i), 0);
                Wire argv[2];
                unsigned n = 0;
                argv[n++] = item.w;
                if (pair(el)) argv[n++] = item.hi;
                Wire pred = call_fn_value(l, fid, scalar(RS_TY_BOOL),
                                          argv, n).w;
                branch(OP_BRZ, pred, next);
                {
                    Wire nd = frame(l, rt);
                    tag_store(l, nd, rt, num(some_v));
                    put(l, nd, layout(l, rt).offsets[0],
                        value(scalar(RS_TY_USIZE), i));
                    set(l, res, value(rt, nd));
                }
                if (is_pos) jump(done);
                mark(next);
                set(l, idx, value(scalar(RS_TY_USIZE),
                                  op2(OP_ADD, i, num(1))));
                jump(loop);
                mark(done);
                return get(l, res);
            }
        }
    }
    if (a.type.kind == RS_TY_SLICE && list->count == 0 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "enumerate") &&
        e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
        (size_t)e->struct_id < l->mod->struct_count &&
        l->mod->structs[e->struct_id].iter_def > 0) {
        Type rt = expr_type(e);
        Wire dest = frame(l, rt);
        int did = l->mod->structs[e->struct_id].iter_def - 1;
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
              num((uint64_t)did + 1));
        {
            int base1 = l->mod->iters[did].base1;
            Value inner = iter_slice_from_def(l, a, base1);
            store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, inner.w);
        }
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, a.hi);
        return value(rt, dest);
    }
    if (a.type.kind == RS_TY_SLICE && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->slice_count) {
        const char *im = e->u.method_call.name;
        size_t iml = e->u.method_call.name_len;
        bool iter_consumer =
            ((RS_STR_EQ(im, iml, "sum") || RS_STR_EQ(im, iml, "min") ||
                          RS_STR_EQ(im, iml, "max"))) ||
            ((RS_STR_EQ(im, iml, "fold") || RS_STR_EQ(im, iml, "find") ||
                          RS_STR_EQ(im, iml, "find_map") ||
                          RS_STR_EQ(im, iml, "min_by_key") ||
                          RS_STR_EQ(im, iml, "max_by_key") ||
                          RS_STR_EQ(im, iml, "next") ||
                          RS_STR_EQ(im, iml, "reduce"))) ||
            ((RS_STR_EQ(im, iml, "product") || RS_STR_EQ(im, iml, "collect"))) ||
            (RS_STR_EQ(im, iml, "nth")) ||
            (RS_STR_EQ(im, iml, "next_back"));
        if (l->mod->slices[a.type.id].is_str &&
            RS_STR_EQ(im, iml, "find") && list->count == 1)
            iter_consumer = false;
        if (iter_consumer) {
            Value sv = iter_slice_from_value_ex(
                l, a, slice_iter_want_ptr(e->u.method_call.receiver));
            /* Bound slice-typed iterators (`let mut it = v.into_iter()`)
             * would restart from fresh state on every call: materialize
             * the state into the binding on first use. */
            const RsExpr *recv3 = e->u.method_call.receiver;
            if (recv3 && recv3->kind == RS_EXPR_VAR &&
                recv3->binding < l->count &&
                l->locals[recv3->binding].value.type.kind == RS_TY_SLICE) {
                Binding *bp3 = &l->locals[recv3->binding];
                bp3->value = sv;
                bp3->memory = false;
                bp3->slots = false;
                bp3->live = WIRE_NONE;
            }
            return iter_method(l, e, sv, list);
        }
    }
    if ((a.type.kind == RS_TY_SLICE || a.type.kind == RS_TY_ARRAY) &&
        list->count == 1 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "contains")) {
        Type et = element(l, a.type);
        Wire base = a.w;
        Wire len = a.type.kind == RS_TY_SLICE
                       ? (a.hi != WIRE_NONE ? a.hi : num(0))
                       : num((int64_t)a.type.len);
        Value needle = args[0];
        if (needle.type.kind == RS_TY_PTR && needle.type.id >= 0 &&
            (size_t)needle.type.id < l->mod->ptr_count &&
            l->mod->ptrs[needle.type.id].elem_type == et.kind &&
            l->mod->ptrs[needle.type.id].elem_struct_id == et.id)
            needle = fetch(l, et, needle.w, 0);
        else
            needle = convert(l, et, needle);
        Binding res = temporary(l, scalar(RS_TY_BOOL));
        set(l, res, value(scalar(RS_TY_BOOL), num(0)));
        Binding idx = temporary(l, scalar(RS_TY_USIZE));
        set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop = label(), done = label();
        mark(loop);
        branch(OP_BRNZ, cmp(CC_EQ, get(l, idx).w, len), done);
        Value item = fetch(l, et, indexed(l, base, et, get(l, idx).w), 0);
        Wire eq = binary(l, RS_BIN_EQ, item, needle).w;
        set(l, res, value(scalar(RS_TY_BOOL),
                          op2(OP_OR, get(l, res).w, eq)));
        set(l, idx, value(scalar(RS_TY_USIZE),
                          op2(OP_ADD, get(l, idx).w, num(1))));
        jump(loop);
        mark(done);
        return get(l, res);
    }
    if (a.type.kind == RS_TY_SLICE) return slice_method(l, e, a, args);
    if (a.type.kind == RS_TY_ARRAY) {
        Type el = element(l, a.type);
        int slid = rs_intern_slice(l->mod, el.kind, el.id, true);
        Type st = type(RS_TY_SLICE, slid);
        Value sv = { st, a.w, num((int64_t)a.type.len) };
        return slice_method(l, e, sv, args);
    }
    if (a.type.kind == RS_TY_STRUCT && list->count == 0 &&
        ((named(e->u.method_call.name, e->u.method_call.name_len, "as_mut")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "as_ref")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "as_pin_mut")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "as_pin_ref")))) {
        Type rt = expr_type(e);
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
        if (rt.kind == RS_TY_PTR ||
            (rt.kind == RS_TY_STRUCT && rt.id == a.type.id))
            return value(rt, a.w);
        return default_value(l, rt);
    }
    if (!e->callee && list->count == 1 &&
        ((a.type.kind != RS_TY_PTR &&
          a.type.kind != RS_TY_SLICE && a.type.kind != RS_TY_DYN) ||
         (a.type.kind == RS_TY_PTR && expr_type(e).kind == RS_TY_PTR)) &&
        named(e->u.method_call.name, e->u.method_call.name_len, "write")) {
        /* MaybeUninit<T>::write is represented by T itself: store the value
         * and return a mutable reference to the storage. */
        Wire addr = a.w;
        unsigned off = 0;
        Type store_ty = a.type;
        if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
            (size_t)a.type.id < l->mod->ptr_count) {
            const RsPtrDef *wpd = &l->mod->ptrs[a.type.id];
            store_ty = type(wpd->elem_type, wpd->elem_struct_id);
        } else if (!record(l, a.type)) {
            Type lt = a.type;
            lvalue_addr(l, e->u.method_call.receiver, &addr, &off, &lt);
        }
        Value nv = typed_expr(l, list->items[0], store_ty);
        put(l, addr, (int)off, nv);
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_PTR) return value(rt, offset(addr, (int)off));
        Type pt = type(RS_TY_PTR, rs_intern_ptr(l->mod, store_ty.kind,
                                                store_ty.id, true));
        return value(pt, offset(addr, (int)off));
    }
    if (a.type.kind == RS_TY_STRUCT && list->count == 0 &&
        a.type.id >= 0 && (size_t)a.type.id < l->mod->struct_count &&
        lower_struct_is_string_like(&l->mod->structs[a.type.id]) &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "clone") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "to_owned"))) {
        Type rt = expr_type(e);
        Wire dest = frame(l, rt);
        copy_bytes(dest, a.w, layout(l, a.type).size);
        return value(rt, dest);
    }
    if (a.type.kind == RS_TY_STRUCT && list->count == 0 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "clone") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "to_vec") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "to_owned"))) {
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_STRUCT && rt.id != a.type.id)
            return default_value(l, rt);
        return a;
    }
    if (a.type.kind == RS_TY_STRUCT && list->count == 0 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "assume_init") ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "into_inner") &&
          !lower_is_builtin_cursor(l->mod, a.type) &&
          !(a.type.id >= 0 && (size_t)a.type.id < l->mod->struct_count &&
            (lower_container_name_starts(l->mod->structs[a.type.id].name,
                                         l->mod->structs[a.type.id].name_len,
                                         "RefCell") ||
             lower_container_name_starts(l->mod->structs[a.type.id].name,
                                         l->mod->structs[a.type.id].name_len,
                                         "Mutex") ||
             lower_container_name_starts(l->mod->structs[a.type.id].name,
                                         l->mod->structs[a.type.id].name_len,
                                         "RwLock") ||
             lower_container_name_starts(l->mod->structs[a.type.id].name,
                                         l->mod->structs[a.type.id].name_len,
                                         "OnceLock") ||
             lower_container_name_starts(l->mod->structs[a.type.id].name,
                                         l->mod->structs[a.type.id].name_len,
                                         "Lazy")))) ||
         named(e->u.method_call.name, e->u.method_call.name_len, "assume_init_ref") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "assume_init_mut"))) {
        if (named(e->u.method_call.name, e->u.method_call.name_len, "into_inner") &&
            a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
            (size_t)a.type.id < l->mod->struct_count) {
            const RsStructDef *isd = &l->mod->structs[a.type.id];
            if (isd->field_count == 1) {
                Type ft = field_type(&isd->fields[0]);
                if (!rs_type_is_unresolved(ft.kind)) {
                    Layout il = layout(l, a.type);
                    Value fv = fetch(l, ft, a.w, (int)il.offsets[0]);
                    Type rt = expr_type(e);
                    if (rt.kind == ft.kind && rt.id == ft.id) return fv;
                    return convert(l, rt, fv);
                }
            }
        }
        return a;
    }
    if (a.type.kind == RS_TY_STRUCT && list->count == 0 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "rev"))
        return a;
    if (a.type.kind == RS_TY_STRUCT &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "debug_list") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "debug_set") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "debug_tuple") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "debug_struct") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "debug_map"))) {
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
        return default_value(l, expr_type(e));
    }
    if (a.type.kind == RS_TY_STRUCT &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "entry") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "entries") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "field")))
        return a;
    if (a.type.kind == RS_TY_STRUCT && list->count == 0 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "finish"))
        return default_value(l, expr_type(e));
    if (rs_type_is_unresolved(a.type.kind))
        return default_value(l, expr_type(e));
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count && list->count == 0 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "to_vec") &&
        (lower_container_name_starts(l->mod->structs[a.type.id].name,
                                     l->mod->structs[a.type.id].name_len, "Box") ||
         lower_container_name_starts(l->mod->structs[a.type.id].name,
                                     l->mod->structs[a.type.id].name_len, "Arc") ||
         lower_container_name_starts(l->mod->structs[a.type.id].name,
                                     l->mod->structs[a.type.id].name_len, "Rc"))) {
        Type rt = expr_type(e);
        Wire dest = frame(l, rt);
        Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
        store(scalar(RS_TY_PTR), dest, 0, ptr);
        return value(rt, dest);
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count && list->count == 0 &&
        l->mod->structs[a.type.id].template_arg_count >= 1 &&
        (lower_container_name_starts(l->mod->structs[a.type.id].name,
                                     l->mod->structs[a.type.id].name_len, "Box") ||
         lower_container_name_starts(l->mod->structs[a.type.id].name,
                                     l->mod->structs[a.type.id].name_len, "Arc") ||
         lower_container_name_starts(l->mod->structs[a.type.id].name,
                                     l->mod->structs[a.type.id].name_len, "Rc"))) {
        const RsStructDef *wsd = &l->mod->structs[a.type.id];
        RsTypeKind ity = wsd->template_args[0];
        if (ity == RS_TY_SLICE || ity == RS_TY_ARRAY) {
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            /* Length lives in word 1 of the wrapper frame for slice
             * pointees; array pointees carry it in the type. */
            Wire blen = ity == RS_TY_SLICE
                            ? load(scalar(RS_TY_USIZE), a.w, 8)
                            : num((int64_t)wsd->template_arg_array_lens[0]);
            if (RS_STR_EQ(mn, ml, "is_empty")) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return value(scalar(RS_TY_BOOL), cmp(CC_EQ, blen, num(0)));
            }
            if (RS_STR_EQ(mn, ml, "len")) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return value(scalar(RS_TY_USIZE), blen);
            }
            if ((RS_STR_EQ(mn, ml, "as_ref")) ||
                (RS_STR_EQ(mn, ml, "as_mut")) ||
                (RS_STR_EQ(mn, ml, "as_slice")) ||
                ((RS_STR_EQ(mn, ml, "as_slice_mut") ||
                              RS_STR_EQ(mn, ml, "as_mut_slice")))) {
                Type rt = expr_type(e);
                if (rt.kind == RS_TY_SLICE || rt.kind == RS_TY_PTR) {
                    Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
                    return (Value){rt, ptr, blen};
                }
            }
        }
    }
    if (lower_is_builtin_cursor(l->mod, a.type)) {
        const RsStructDef *bcs = &l->mod->structs[a.type.id];
        {
            const char *cmn = e->u.method_call.name;
            size_t cml = e->u.method_call.name_len;
            Type inner = type(bcs->template_args[0], bcs->template_arg_sids[0]);
            if (!list->count &&
                (named(cmn, cml, "get_ref") || named(cmn, cml, "get_mut"))) {
                Type rt = expr_type(e);
                Layout cr = layout(l, a.type);
                Wire addr = offset(a.w, cr.offsets[0]);
                if (rt.kind == RS_TY_PTR) return value(rt, addr);
                return value(rt, addr);
            }
            if (!list->count && named(cmn, cml, "into_inner")) {
                Layout cr = layout(l, a.type);
                return fetch(l, inner, a.w, (int)cr.offsets[0]);
            }
            if (!list->count && named(cmn, cml, "position"))
                return value(scalar(RS_TY_U64), num(0));
            if (list->count == 1 && named(cmn, cml, "set_position"))
                return unit();
        }
    }
    if (named(e->u.method_call.name, e->u.method_call.name_len, "maybe_resolve") &&
        list->count == 1 && e->type == RS_TY_ENUM && e->struct_id >= 0 &&
        (size_t)e->struct_id < l->mod->enum_count) {
        Type rt = expr_type(e);
        const RsEnumDef *ed = &l->mod->enums[rt.id];
        int sv = rs_find_enum_variant(ed, "Some", 4);
        Value arg = args[0];
        if (arg.type.kind == RS_TY_ENUM && arg.type.id == rt.id) return arg;
        if (sv >= 0 && ed->variants[sv].has_payload) {
            Wire dest = frame(l, rt);
            tag_store(l, dest, rt, num(sv));
            put(l, dest, layout(l, rt).offsets[0],
                convert(l, variant_type(&ed->variants[sv]), arg));
            return value(rt, dest);
        }
        return default_value(l, rt);
    }
    if ((named(e->u.method_call.name, e->u.method_call.name_len, "maybe_min") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "maybe_max") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "maybe_clamp") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "maybe_add") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "maybe_sub")) &&
        (list->count == 1 || list->count == 2)) {
        Type rt = expr_type(e);
        if (rt.kind == a.type.kind && rt.id == a.type.id) return a;
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        e->u.method_call.args.count == 2 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "zip_map") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "zip_size"))) {
        const RsStructDef *isd = &l->mod->structs[a.type.id];
        Type rt = expr_type(e);
        if (isd->is_instance && isd->template_sid >= 0 &&
            isd->template_arg_count == 1 && rt.kind == RS_TY_STRUCT &&
            rt.id >= 0 && (size_t)rt.id < l->mod->struct_count) {
            const RsStructDef *osd = &l->mod->structs[rt.id];
            Value other = args[0];
            int fid = find_fn_idx(l->mod, list->items[1]);
            if (fid >= 0 && other.type.kind == RS_TY_STRUCT &&
                other.type.id >= 0 &&
                (size_t)other.type.id < l->mod->struct_count &&
                osd->field_count == isd->field_count &&
                l->mod->structs[other.type.id].field_count == isd->field_count) {
                Wire dest = frame(l, rt);
                Layout il = layout(l, a.type), ol = layout(l, rt);
                Layout ol2 = layout(l, other.type);
                for (size_t i = 0; i < isd->field_count; i++) {
                    Type ift = field_type(&isd->fields[i]);
                    Type oft = field_type(&osd->fields[i]);
                    Value fv = fetch(l, ift, a.w, (int)il.offsets[i]);
                    Type oft2 = field_type(&l->mod->structs[other.type.id].fields[i]);
                    Value ov = fetch(l, oft2, other.w, (int)ol2.offsets[i]);
                    Wire argv[4];
                    unsigned n = 0;
                    argv[n++] = fv.w;
                    if (pair(ift)) argv[n++] = fv.hi;
                    argv[n++] = ov.w;
                    if (pair(oft2)) argv[n++] = ov.hi;
                    Value mv = call_fn_value(l, fid, oft, argv, n);
                    put(l, dest, (int)ol.offsets[i], convert(l, oft, mv));
                }
                return value(rt, dest);
            }
        }
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        e->u.method_call.args.count == 2 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "zip_size")) {
        const RsStructDef *isd = &l->mod->structs[a.type.id];
        Type rt = expr_type(e);
        if (isd->is_instance && isd->template_sid >= 0 &&
            isd->template_arg_count == 1 && rt.kind == RS_TY_STRUCT &&
            rt.id >= 0 && (size_t)rt.id < l->mod->struct_count) {
            const RsStructDef *osd = &l->mod->structs[rt.id];
            Value other = args[0];
            int fid = find_fn_idx(l->mod, list->items[1]);
            if (fid >= 0 && other.type.kind == RS_TY_STRUCT &&
                other.type.id >= 0 &&
                (size_t)other.type.id < l->mod->struct_count &&
                osd->field_count == isd->field_count &&
                l->mod->structs[other.type.id].field_count == 2 &&
                isd->field_count == 4) {
                Wire dest = frame(l, rt);
                Layout il = layout(l, a.type), ol = layout(l, rt);
                Layout ol2 = layout(l, other.type);
                for (size_t i = 0; i < 4; i++) {
                    Type ift = field_type(&isd->fields[i]);
                    Type oft = field_type(&osd->fields[i]);
                    Value fv = fetch(l, ift, a.w, (int)il.offsets[i]);
                    size_t oi = i < 2 ? 0 : 1;
                    Type oft2 = field_type(&l->mod->structs[other.type.id].fields[oi]);
                    Value ov = fetch(l, oft2, other.w, (int)ol2.offsets[oi]);
                    Wire argv[4];
                    unsigned n = 0;
                    argv[n++] = fv.w;
                    if (pair(ift)) argv[n++] = fv.hi;
                    argv[n++] = ov.w;
                    if (pair(oft2)) argv[n++] = ov.hi;
                    Value mv = call_fn_value(l, fid, oft, argv, n);
                    put(l, dest, (int)ol.offsets[i], convert(l, oft, mv));
                }
                return value(rt, dest);
            }
        }
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        e->u.method_call.args.count == 1 &&
        ((named(e->u.method_call.name, e->u.method_call.name_len, "map")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "map_width")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "map_height")))) {
        const RsStructDef *isd = &l->mod->structs[a.type.id];
        Type rt = expr_type(e);
        if (isd->is_instance && isd->template_sid >= 0 &&
            isd->template_arg_count == 1 && rt.kind == RS_TY_STRUCT &&
            rt.id >= 0 && (size_t)rt.id < l->mod->struct_count) {
            const RsStructDef *osd = &l->mod->structs[rt.id];
            if (osd->field_count == isd->field_count) {
                const RsExpr *farg = list->items[0];
                bool some_path = farg &&
                    ((farg->kind == RS_EXPR_PATH &&
                      RS_STR_EQ(farg->u.path.member, farg->u.path.member_len, "Some")) ||
                     (farg->kind == RS_EXPR_VAR && RS_STR_EQ(farg->u.var.name, farg->u.var.len, "Some")));
                int fid = (!some_path && farg) ? find_fn_idx(l->mod, farg) : -1;
                if (some_path || fid >= 0) {
                    Wire dest = frame(l, rt);
                    Layout il = layout(l, a.type), ol = layout(l, rt);
                    bool is_width = named(e->u.method_call.name,
                                          e->u.method_call.name_len, "map_width");
                    bool is_height = named(e->u.method_call.name,
                                           e->u.method_call.name_len, "map_height");
                    for (size_t i = 0; i < isd->field_count; i++) {
                        Type ift = field_type(&isd->fields[i]);
                        Type oft = field_type(&osd->fields[i]);
                        Value fv = fetch(l, ift, a.w, (int)il.offsets[i]);
                        bool apply = true;
                        if (is_width || is_height) {
                            const char *fnm = isd->fields[i].name;
                            size_t fnl = isd->fields[i].name_len;
                            apply = (is_width && RS_STR_EQ(fnm, fnl, "width")) ||
                                    (is_height && RS_STR_EQ(fnm, fnl, "height"));
                        }
                        Value mv = fv;
                        if (apply) {
                            if (some_path && oft.kind == RS_TY_ENUM &&
                                oft.id >= 0 &&
                                (size_t)oft.id < l->mod->enum_count) {
                                const RsEnumDef *oed = &l->mod->enums[oft.id];
                                int sv = rs_find_enum_variant(oed, "Some", 4);
                                if (sv >= 0 && oed->variants[sv].has_payload) {
                                    Wire ed = frame(l, oft);
                                    tag_store(l, ed, oft, num(sv));
                                    put(l, ed, layout(l, oft).offsets[0],
                                        convert(l, variant_type(&oed->variants[sv]), fv));
                                    mv = value(oft, ed);
                                }
                            } else if (fid >= 0) {
                                Wire argv[2];
                                unsigned n = 0;
                                argv[n++] = fv.w;
                                if (pair(ift)) argv[n++] = fv.hi;
                                mv = call_fn_value(l, fid, oft, argv, n);
                            }
                        }
                        put(l, dest, (int)ol.offsets[i], convert(l, oft, mv));
                    }
                    return value(rt, dest);
                }
            }
        }
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count) {
        const RsStructDef *wsd = &l->mod->structs[a.type.id];
        const char *rwn = e->u.method_call.name;
        size_t rwl = e->u.method_call.name_len;
        if (lower_container_name_starts(wsd->name, wsd->name_len, "RwLock") &&
            ((RS_STR_EQ(rwn, rwl, "read")) ||
             (RS_STR_EQ(rwn, rwl, "write")) ||
             (RS_STR_EQ(rwn, rwl, "try_read")) ||
             (RS_STR_EQ(rwn, rwl, "try_write")))) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            Type rt = expr_type(e);
            if ((rwl == 8 || rwl == 9) && rt.kind == RS_TY_ENUM &&
                rt.id >= 0 && (size_t)rt.id < l->mod->enum_count) {
                const RsEnumDef *oed = &l->mod->enums[rt.id];
                int sv = rs_find_enum_variant(oed, "Some", 4);
                if (sv >= 0 && oed->variants[sv].has_payload) {
                    Wire dest = frame(l, rt);
                    tag_store(l, dest, rt, num(sv));
                    Type pt = variant_type(&oed->variants[sv]);
                    put(l, dest, layout(l, rt).offsets[0], default_value(l, pt));
                    return value(rt, dest);
                }
            }
            return default_value(l, rt);
        }
        if (lower_container_name_starts(wsd->name, wsd->name_len, "RefCell") &&
            ((RS_STR_EQ(rwn, rwl, "replace")) ||
             (RS_STR_EQ(rwn, rwl, "swap")) ||
             (RS_STR_EQ(rwn, rwl, "take")))) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            return default_value(l, expr_type(e));
        }
        bool wr =
            lower_container_name_starts(wsd->name, wsd->name_len, "Lazy") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "OnceLock") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "Mutex") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "RefCell") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "Box") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "Arc") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "Rc") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "RwLockReadGuard") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "RwLockWriteGuard") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "MutexGuard") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "MappedRwLockReadGuard") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "MappedRwLockWriteGuard") ||
            lower_container_name_starts(wsd->name, wsd->name_len, "MappedMutexGuard") ||
            lower_is_synthetic_ref_guard(wsd->name, wsd->name_len);
        if ((lower_container_name_starts(wsd->name, wsd->name_len, "OnceLock") ||
             lower_container_name_starts(wsd->name, wsd->name_len, "LazyLock")) &&
            wsd->template_arg_count >= 1) {
            const char *on = e->u.method_call.name;
            size_t onl = e->u.method_call.name_len;
            size_t tac = wsd->template_arg_count;
            Type inner = type(wsd->template_args[tac - 1],
                              wsd->template_arg_sids[tac - 1]);
            if ((RS_STR_EQ(on, onl, "get_or_init")) &&
                list->count == 1) {
                int fid = find_fn_idx(l->mod, list->items[0]);
                const RsExpr *recv0 = e->u.method_call.receiver;
                bool cached = recv0 && recv0->kind == RS_EXPR_VAR &&
                    recv0->constant &&
                    const_is_storage_static(l, recv0->constant - 1);
                unsigned inner_bytes = layout(l, inner).size;
                if (!inner_bytes) inner_bytes = 8;
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                if (cached) {
                    Wire slot_addr = static_global_addr(l, recv0->constant - 1);
                    Binding ptrb = temporary(l, scalar(RS_TY_PTR));
                    set(l, ptrb, value(scalar(RS_TY_PTR),
                                       load(scalar(RS_TY_PTR), slot_addr, 0)));
                    unsigned have = label();
                    branch(OP_BRNZ, get(l, ptrb).w, have);
                    {
                        Value v = default_value(l, inner);
                        if (fid >= 0)
                            v = call_fn_value(l, fid, inner, NULL, 0);
                        Wire sz = num(inner_bytes);
                        Wire mem = call(l, true,
                                        runtime_alloc_fn("malloc", 1, true),
                                        scalar(RS_TY_PTR), &sz, 1);
                        put(l, mem, 0, v);
                        store(scalar(RS_TY_PTR), slot_addr, 0, mem);
                        set(l, ptrb, value(scalar(RS_TY_PTR), mem));
                    }
                    mark(have);
                    return value(expr_type(e), get(l, ptrb).w);
                }
                Value v = default_value(l, inner);
                if (fid >= 0)
                    v = call_fn_value(l, fid, inner, NULL, 0);
                Wire sz = num(inner_bytes);
                Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                scalar(RS_TY_PTR), &sz, 1);
                put(l, mem, 0, v);
                return value(expr_type(e), mem);
            }
            if (RS_STR_EQ(on, onl, "force") && !list->count) {
                Wire slot = frame(l, inner);
                put(l, slot, 0, default_value(l, inner));
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return value(expr_type(e), slot);
            }
            if ((RS_STR_EQ(on, onl, "get")) ||
                (RS_STR_EQ(on, onl, "get_mut"))) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return default_value(l, expr_type(e));
            }
            if (RS_STR_EQ(on, onl, "is_initialized")) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return value(scalar(RS_TY_BOOL), num(1));
            }
        }
        if (wr) {
            const char *wmn = e->u.method_call.name;
            size_t wml = e->u.method_call.name_len;
            if ((lower_container_name_starts(wsd->name, wsd->name_len, "RefCell") ||
                 lower_container_name_starts(wsd->name, wsd->name_len, "Mutex") ||
                 lower_container_name_starts(wsd->name, wsd->name_len, "RwLock")) &&
                wsd->template_arg_count >= 1 && list->count == 0 &&
                RS_STR_EQ(wmn, wml, "into_inner")) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Type inner = lower_shared_inner_type(wsd);
                Wire handle = lower_shared_handle_from_value(l, a);
                return fetch(l, inner, handle, 0);
            }
            if (lower_container_name_starts(wsd->name, wsd->name_len, "RefCell") &&
                wsd->template_arg_count >= 1 && list->count == 0 &&
                (RS_STR_EQ(wmn, wml, "borrow") ||
                 RS_STR_EQ(wmn, wml, "borrow_mut"))) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Wire handle = load(scalar(RS_TY_PTR), a.w, 0);
                if (RS_STR_EQ(wmn, wml, "borrow_mut")) {
                    Type inner = lower_shared_inner_type(wsd);
                    unsigned meta = lower_shared_meta_off(l, inner);
                    Wire flag = load(scalar(RS_TY_I64),
                                     offset(handle, (int)meta), 0);
                    unsigned ok = label();
                    branch(OP_BRZ, flag, ok);
                    fail(l, e->span.line);
                    mark(ok);
                    store(scalar(RS_TY_I64), offset(handle, (int)meta), 0, num(1));
                    if (e != l->let_root_init)
                        store(scalar(RS_TY_I64), offset(handle, (int)meta), 0, num(0));
                }
                Type rt = expr_type(e);
                return value(rt, handle);
            }
            if (lower_container_name_starts(wsd->name, wsd->name_len, "Mutex") &&
                wsd->template_arg_count >= 1 && list->count == 0 &&
                (RS_STR_EQ(wmn, wml, "lock") ||
                 RS_STR_EQ(wmn, wml, "try_lock"))) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Wire handle = load(scalar(RS_TY_PTR), a.w, 0);
                Type rt = expr_type(e);
                return value(rt, handle);
            }
            if (lower_container_name_starts(wsd->name, wsd->name_len, "Box") &&
                list->count == 0 &&
                (RS_STR_EQ(wmn, wml, "into_iter") ||
                 RS_STR_EQ(wmn, wml, "iter") ||
                 RS_STR_EQ(wmn, wml, "iter_mut"))) {
                Type rt = expr_type(e);
                int dynid = -1;
                if (wsd->field_count >= 1) {
                    const RsStructField *bf = &wsd->fields[0];
                    if (bf->type == RS_TY_DYN && bf->struct_id >= 0)
                        dynid = bf->struct_id;
                    else if (bf->elem_type == RS_TY_DYN &&
                             bf->elem_struct_id >= 0)
                        dynid = bf->elem_struct_id;
                }
                if (dynid >= 0 && dynid < (int)l->mod->dyn_count &&
                    rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
                    (size_t)rt.id < l->mod->struct_count &&
                    l->mod->structs[rt.id].iter_def > 0) {
                    const RsDynDef *dd9 = &l->mod->dyns[dynid];
                    if (lower_trait_name_eq(dd9->trait_name, dd9->trait_len,
                                            "Iterator", 8)) {
                        Value dv = fetch(l, type(RS_TY_DYN, dynid), a.w, 0);
                        Wire dest = frame(l, rt);
                        uint32_t sz = layout(l, rt).size;
                        if (sz) copy_bytes(dest, dv.w, sz);
                        return value(rt, dest);
                    }
                }
            }
            bool wm =
                (RS_STR_EQ(wmn, wml, "len")) ||
                (RS_STR_EQ(wmn, wml, "is_empty")) ||
                (RS_STR_EQ(wmn, wml, "iter")) ||
                (RS_STR_EQ(wmn, wml, "iter_mut")) ||
                (RS_STR_EQ(wmn, wml, "into_iter")) ||
                (RS_STR_EQ(wmn, wml, "as_slice")) ||
                ((RS_STR_EQ(wmn, wml, "as_slice_mut") ||
                               RS_STR_EQ(wmn, wml, "as_mut_slice"))) ||
                (RS_STR_EQ(wmn, wml, "drain")) ||
                (RS_STR_EQ(wmn, wml, "get")) ||
                (RS_STR_EQ(wmn, wml, "get_mut")) ||
                (RS_STR_EQ(wmn, wml, "pop")) ||
                (RS_STR_EQ(wmn, wml, "first")) ||
                (RS_STR_EQ(wmn, wml, "last")) ||
                (RS_STR_EQ(wmn, wml, "clear")) ||
                (RS_STR_EQ(wmn, wml, "replace")) ||
                (RS_STR_EQ(wmn, wml, "read")) ||
                (RS_STR_EQ(wmn, wml, "write")) ||
                (RS_STR_EQ(wmn, wml, "try_read")) ||
                (RS_STR_EQ(wmn, wml, "try_write")) ||
                (RS_STR_EQ(wmn, wml, "lock")) ||
                (RS_STR_EQ(wmn, wml, "try_lock")) ||
                (RS_STR_EQ(wmn, wml, "borrow")) ||
                (RS_STR_EQ(wmn, wml, "borrow_mut")) ||
                (RS_STR_EQ(wmn, wml, "try_borrow")) ||
                (RS_STR_EQ(wmn, wml, "try_borrow_mut")) ||
                ((RS_STR_EQ(wmn, wml, "windows") ||
                              RS_STR_EQ(wmn, wml, "rchunks"))) ||
                (RS_STR_EQ(wmn, wml, "chunks")) ||
                (RS_STR_EQ(wmn, wml, "chunks_exact")) ||
                (RS_STR_EQ(wmn, wml, "chunks_exact_mut"));
            if (wm) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                if (RS_STR_EQ(wmn, wml, "len"))
                    return value(scalar(RS_TY_USIZE), num(0));
                if (RS_STR_EQ(wmn, wml, "is_empty"))
                    return value(scalar(RS_TY_BOOL), num(1));
                return default_value(l, expr_type(e));
            }
        }
    }
    if (a.type.kind == RS_TY_STRUCT && !list->count &&
        ((named(e->u.method_call.name, e->u.method_call.name_len, "try_borrow")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "try_borrow_mut")))) {
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
        return default_value(l, expr_type(e));
    }
if (!list->count &&
        ((named(e->u.method_call.name, e->u.method_call.name_len, "to_string")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "to_string_lossy")) ||
         (named(e->u.method_call.name, e->u.method_call.name_len, "into_owned")))) {
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
            (size_t)rt.id < l->mod->struct_count &&
            lower_struct_is_string_like(&l->mod->structs[rt.id]) &&
            named(e->u.method_call.name, e->u.method_call.name_len,
                  "to_string_lossy"))
            return lower_utf8_lossy_value(l, rt,
                                          e->u.method_call.receiver, a);
        if (rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
            (size_t)rt.id < l->mod->struct_count &&
            lower_container_name_starts(l->mod->structs[rt.id].name,
                                       l->mod->structs[rt.id].name_len,
                                       "String")) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            if (a.type.kind == RS_TY_BOOL) {
                Wire dest = frame(l, rt);
                unsigned is_false = label(), done = label();
                branch(OP_BRZ, a.w, is_false);
                store(scalar(RS_TY_PTR), dest, 0, literal("true", 5));
                store(scalar(RS_TY_USIZE), dest, 8, num(4));
                jump(done);
                mark(is_false);
                store(scalar(RS_TY_PTR), dest, 0, literal("false", 6));
                store(scalar(RS_TY_USIZE), dest, 8, num(5));
                mark(done);
                return value(rt, dest);
            }
            if (fp(a.type)) {
                Wire dest = frame(l, rt);
                Wire tsz = num(64);
                Wire tmp = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                scalar(RS_TY_PTR), &tsz, 1);
                Type fparms[2] = { scalar(RS_TY_PTR),
                                   scalar(a.type.kind == RS_TY_F32
                                              ? RS_TY_F32 : RS_TY_F64) };
                int fid3 = runtime_cfrt_fn(l,
                                 a.type.kind == RS_TY_F32
                                     ? "cf_rust_fmt_f32" : "cf_rust_fmt_f64",
                                 scalar(RS_TY_I64), fparms, 2);
                Wire fargs[2] = { tmp, convert(l, fparms[1], a).w };
                (void)call(l, true, fid3, scalar(RS_TY_I64), fargs, 2);
                store(scalar(RS_TY_PTR), dest, 0, tmp);
        {
            Wire one9[1] = { tmp };
            Wire flen9 = call(l, true, runtime_strlen(), scalar(RS_TY_USIZE), one9, 1);
            store(scalar(RS_TY_USIZE), dest, 8, flen9);
        }
                return value(rt, dest);
            }
            if (a.type.kind >= RS_TY_I8 && a.type.kind <= RS_TY_USIZE)
                return string_from_int(l, rt, a);
            /* String::to_string copies the string (like clone). */
            {
                Wire src9 = WIRE_NONE;
                if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
                    (size_t)a.type.id < l->mod->struct_count &&
                    lower_struct_is_string_like(&l->mod->structs[a.type.id]))
                    src9 = a.w;
                else if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
                         (size_t)a.type.id < l->mod->ptr_count &&
                         l->mod->ptrs[a.type.id].elem_type == RS_TY_STRUCT &&
                         l->mod->ptrs[a.type.id].elem_struct_id >= 0 &&
                         (size_t)l->mod->ptrs[a.type.id].elem_struct_id <
                             l->mod->struct_count &&
                         lower_struct_is_string_like(
                             &l->mod->structs[l->mod->ptrs[a.type.id]
                                                  .elem_struct_id]))
                    src9 = a.w;
                if (src9 != WIRE_NONE) {
                    Wire dest = frame(l, rt);
                    unsigned sz9 = layout(l, rt).size;
                    copy_bytes(dest, src9, sz9 ? sz9 : 16);
                    return value(rt, dest);
                }
            }
            /* String is a single data pointer and std code treats it as a
             * C string, so an empty String must point at a NUL byte rather
             * than NULL. */
            Wire dest = frame(l, rt);
            store(scalar(RS_TY_PTR), dest, 0, literal("", 1));
            if (rt.id >= 0 && (size_t)rt.id < l->mod->struct_count &&
                l->mod->structs[rt.id].field_count >= 2)
                store(scalar(RS_TY_USIZE), dest, 8, num(0));
            return value(rt, dest);
        }
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count) {
        const RsStructDef *fsd = &l->mod->structs[a.type.id];
        size_t ml = e->u.method_call.name_len;
        if (fsd->name_len + 2 + ml < 1024) {
            char fm[1024];
            memcpy(fm, fsd->name, fsd->name_len);
            fm[fsd->name_len] = '_';
            fm[fsd->name_len + 1] = '_';
            memcpy(fm + fsd->name_len + 2, e->u.method_call.name, ml);
            size_t fl = fsd->name_len + 2 + ml;
            for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
                const RsFn *cf = &l->mod->fns[fi];
                if (cf->type_param_count > 0) continue;
                if (!rs_slice_eq(cf->name, cf->name_len, fm, fl))
                    continue;
                if (cf->param_count != list->count + 1) continue;
                Type ret = expr_type(e);
                bool hidden = indirect_result(l, ret);
                Wire dest = hidden ? frame(l, ret) : WIRE_NONE;
                Wire argv[MAX_CALL_ARGS];
                unsigned n = 0;
                if (hidden) argv[n++] = dest;
                Type p0t = param_type(&cf->params[0]);
                if (cf->params[0].is_ref && !record(l, p0t) && p0t.kind != RS_TY_SLICE) {
                    const RsExpr *re = e->u.method_call.receiver;
                    bool direct_ref = false;
                    if (re && re->type == RS_TY_PTR && re->struct_id >= 0 &&
                        (size_t)re->struct_id < l->mod->ptr_count) {
                        const RsPtrDef *pd = &l->mod->ptrs[re->struct_id];
                        direct_ref = pd->elem_type == p0t.kind &&
                                     pd->elem_struct_id == p0t.id;
                    }
                    if (direct_ref) {
                        argv[n++] = a.w;
                    } else {
                        Wire tmp = frame(l, p0t);
                        put(l, tmp, 0, a);
                        argv[n++] = tmp;
                    }
                } else {
                    argv[n++] = a.w;
                    if (pair(p0t)) argv[n++] = a.hi;
                }
                for (size_t j = 0; j < list->count; j++) {
                    const RsParam *p = &cf->params[j + 1];
                    Type pt = param_type(p);
                    Value v = args[j];
                    if (p->is_ref && !record(l, pt) && pt.kind != RS_TY_SLICE) {
                        const RsExpr *ae = list->items[j];
                        bool direct_ref = false;
                        if (ae && ae->type == RS_TY_PTR && ae->struct_id >= 0 &&
                            (size_t)ae->struct_id < l->mod->ptr_count) {
                            direct_ref = ref_pointee_matches(
                                l, pt, type(ae->type, ae->struct_id));
                        }
                        if (direct_ref) {
                            argv[n++] = v.w;
                        } else {
                            Wire tmp = frame(l, pt);
                            put(l, tmp, 0, v);
                            argv[n++] = tmp;
                        }
                    } else {
                        argv[n++] = v.w;
                        if (pair(pt)) argv[n++] = v.hi;
                    }
                }
                Wire w = call_resolved(l, (int)fi,
                                       hidden ? scalar(RS_TY_VOID) : ret, argv, n);
                if (hidden) return fetch(l, ret, dest, 0);
                if (ret.kind == RS_TY_VOID) return unit();
                return value(ret, fp(ret) ? w : narrow(ret, w));
            }
        }
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        memmem(l->mod->structs[a.type.id].name,
               l->mod->structs[a.type.id].name_len, "Formatter", 9)) {
        const char *fmn = e->u.method_call.name;
        size_t fml = e->u.method_call.name_len;
        if (list->count == 0 &&
            (named(fmn, fml, "alternate") ||
             named(fmn, fml, "sign_plus") ||
             named(fmn, fml, "sign_minus") ||
             named(fmn, fml, "debug_lower_hex") ||
             named(fmn, fml, "debug_upper_hex")))
            return value(scalar(RS_TY_BOOL), num(0));
        if (list->count == 0 && (named(fmn, fml, "width") ||
                                 named(fmn, fml, "precision")))
            return default_value(l, expr_type(e));
        if (list->count == 0 && named(fmn, fml, "fill"))
            return value(scalar(RS_TY_CHAR), num(' '));
    }
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "clone") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "to_owned") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "to_string")) &&
        l->mod->structs[a.type.id].name_len >= 7 &&
        memcmp(l->mod->structs[a.type.id].name +
               l->mod->structs[a.type.id].name_len - 7, "CString", 7) == 0) {
        /* CString is an opaque single-handle struct in the prelude;
         * clone/to_owned/to_string copy the frame. */
        Type et = expr_type(e);
        if (rs_type_is_unresolved(et.kind) || et.kind == RS_TY_VOID)
            et = a.type;
        Wire dest = frame(l, et);
        Layout el = layout(l, et);
        copy_bytes(dest, a.w, el.size ? el.size : 8);
        return value(et, dest);
    }
    if (a.type.kind == RS_TY_STRUCT) {
        cf_micro_diag_error_at(e->span.line, e->span.col,
                               "unsupported method '%.*s' on struct '%.*s' (id=%d)",
                               (int)e->u.method_call.name_len, e->u.method_call.name,
                               (a.type.id >= 0 && (size_t)a.type.id < l->mod->struct_count)
                                   ? (int)l->mod->structs[a.type.id].name_len : 1,
                               (a.type.id >= 0 && (size_t)a.type.id < l->mod->struct_count)
                                   ? l->mod->structs[a.type.id].name : "?",
                               a.type.id);
    }
    /* Method calls on &Enum (e.g. `(&opt).unwrap()`) autoderef to the
     * enum value for the Option/Result method lowering below. */
    while (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
           (size_t)a.type.id < l->mod->ptr_count &&
           l->mod->ptrs[a.type.id].elem_type == RS_TY_ENUM &&
           l->mod->ptrs[a.type.id].elem_struct_id >= 0 &&
           (size_t)l->mod->ptrs[a.type.id].elem_struct_id < l->mod->enum_count) {
        Type et2 = type(RS_TY_ENUM, l->mod->ptrs[a.type.id].elem_struct_id);
        a = fetch(l, et2, a.w, 0);
    }
    /* Primitive Debug/Display: `fmt` appends the formatted receiver
     * to the Formatter buffer ([0]=buf ptr, [8]=pos) and returns Ok. */
    if (named(e->u.method_call.name, e->u.method_call.name_len, "fmt") &&
        list->count == 1 &&
        ((a.type.kind >= RS_TY_BOOL && a.type.kind <= RS_TY_F64) ||
         (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
          (size_t)a.type.id < l->mod->ptr_count &&
          l->mod->ptrs[a.type.id].elem_type >= RS_TY_BOOL &&
          l->mod->ptrs[a.type.id].elem_type <= RS_TY_F64))) {
        Value fv = args[0];
        if (a.type.kind == RS_TY_PTR)
            a = fetch(l, scalar(l->mod->ptrs[a.type.id].elem_type), a.w, 0);
        Wire fbuf = load(scalar(RS_TY_PTR), fv.w, 0);
        Binding fpos = temporary(l, scalar(RS_TY_USIZE));
        set(l, fpos, value(scalar(RS_TY_USIZE),
                           load(scalar(RS_TY_USIZE), fv.w, 8)));
        if (a.type.kind == RS_TY_BOOL) {
            unsigned is_true = label(), done2 = label();
            branch(OP_BRZ, a.w, is_true);
            fmt_append_range(l, fbuf, &fpos, literal("true", 4), num(4));
            jump(done2);
            mark(is_true);
            fmt_append_range(l, fbuf, &fpos, literal("false", 5), num(5));
            mark(done2);
        } else if (fp(a.type)) {
            Wire tsz = num(64);
            Wire tmp = call(l, true, runtime_alloc_fn("malloc", 1, true),
                            scalar(RS_TY_PTR), &tsz, 1);
            Wire fargs[3] = { tmp, num(64), literal("%g", 2) };
            (void)call(l, true, runtime("snprintf", true), scalar(RS_TY_I32), fargs, 3);
            Wire one[1] = { tmp };
            Wire flen = call(l, true, runtime_strlen(), scalar(RS_TY_USIZE), one, 1);
            fmt_append_range(l, fbuf, &fpos, tmp, flen);
        } else {
            fmt_append_int(l, fbuf, &fpos, a);
        }
        store(scalar(RS_TY_USIZE), fv.w, 8, get(l, fpos).w);
        return fmt_ok_result(l, expr_type(e));
    }
    if (a.type.kind == RS_TY_ENUM && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->enum_count &&
        !list->count &&
        named(e->u.method_call.name, e->u.method_call.name_len, "collect")) {
        Type rt = expr_type(e);
        Type vet;
        if (rt.kind == RS_TY_STRUCT && lower_vec_info(l, rt, &vet)) {
            const RsEnumDef *eed = &l->mod->enums[a.type.id];
            char nm[1024];
            int fid = -1;
            if (eed->name_len + 6 < sizeof(nm)) {
                memcpy(nm, eed->name, eed->name_len);
                memcpy(nm + eed->name_len, "__next", 6);
                for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
                    const RsFn *cf = &l->mod->fns[fi];
                    if (rs_slice_eq(cf->name, cf->name_len, nm,
                                    eed->name_len + 6)) {
                        fid = (int)fi;
                        break;
                    }
                }
            }
            if (fid >= 0) {
                int fidx = fid;
                const RsFn *nf = &l->mod->fns[fidx];
                Type not = type(nf->ret_type, nf->ret_struct_id);
                Wire dest = frame(l, rt);
                vec_init_field(l, dest, vet, num(0));
                unsigned loop = label(), have = label(), done = label();
                mark(loop);
                Wire argv[1] = { a.w };
                Value next = call_fn_value(l, fidx, not, argv, 1);
                if (next.type.kind == RS_TY_ENUM && next.type.id >= 0 &&
                    (size_t)next.type.id < l->mod->enum_count) {
                    const RsEnumDef *ned = &l->mod->enums[next.type.id];
                    int some = rs_find_enum_variant(ned, "Some", 4);
                    branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some)), have);
                    jump(done);
                    mark(have);
                    Value pv = payload(l, next, some);
                    vec_push_field(l, dest, vet, convert(l, vet, pv));
                    jump(loop);
                    mark(done);
                    return value(rt, dest);
                }
                return default_value(l, rt);
            }
        }
    }
    if (a.type.kind != RS_TY_ENUM) return numeric_method(l, e, a, args);
    return enum_method(l, e, a, args);
}

static Value enum_method(Lower *l, const RsExpr *e, Value a, Value *args) {
    const RsExprList *list = &e->u.method_call.args;
    const RsEnumDef *ed = &l->mod->enums[a.type.id];
    int ok = rs_find_enum_variant(ed, "Some", 4);
    if (ok < 0) ok = rs_find_enum_variant(ed, "Ok", 2);
    const char *name = e->u.method_call.name;
    size_t len = e->u.method_call.name_len;
    if (named(name, len, "clone") && !list->count) return a;
    if ((named(name, len, "copied") || named(name, len, "cloned")) &&
        !list->count && ok >= 0) {
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int rsome = rs_find_enum_variant(red, "Some", 4);
            int rnone = rs_find_enum_variant(red, "None", 4);
            if (rsome >= 0 && rnone >= 0 && ed->variants[ok].has_payload) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Type spt = variant_type(&ed->variants[ok]);
                Type rpt = variant_type(&red->variants[rsome]);
                Wire dest = frame(l, rt);
                Wire is_some = cmp(CC_EQ, tag(l, a), num(ok));
                unsigned have = label(), end = label();
                tag_store(l, dest, rt, num(rnone));
                branch(OP_BRZ, is_some, end);
                mark(have);
                tag_store(l, dest, rt, num(rsome));
                Value spv = payload(l, a, ok);
                Value rv = spv;
                if (spt.kind == RS_TY_PTR && rpt.kind != RS_TY_PTR)
                    rv = fetch(l, rpt, spv.w, 0);
                else
                    rv = convert(l, rpt, spv);
                put(l, dest, layout(l, rt).offsets[0], rv);
                mark(end);
                return value(rt, dest);
            }
        }
    }
    if (named(name, len, "take") && !list->count) {
        int none_v = rs_find_enum_variant(ed, "None", 4);
        if (none_v >= 0) {
            Binding prev = temporary(l, a.type);
            set(l, prev, a);
            if (record(l, a.type)) store(scalar(RS_TY_I32), a.w, 0, num(none_v));
            return get(l, prev);
        }
    }
    if (named(name, len, "replace") && list->count == 1) {
        int none_v = rs_find_enum_variant(ed, "None", 4);
        if (args[0].type.kind == a.type.kind && args[0].type.id == a.type.id) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
            return args[0];
        }
        if (ok >= 0 && none_v >= 0) {
            Binding prev = temporary(l, a.type);
            set(l, prev, a);
            if (record(l, a.type)) {
                store(scalar(RS_TY_I32), a.w, 0, num(ok));
                Type pt = variant_type(&ed->variants[ok]);
                put(l, a.w, layout(l, a.type).offsets[0], convert(l, pt, args[0]));
            }
            return get(l, prev);
        }
    }
    if (named(name, len, "flatten") && !list->count) {
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        Type rt = expr_type(e);
        if (some_v >= 0 && rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int rnone = rs_find_enum_variant(red, "None", 4);
            int rsome = rs_find_enum_variant(red, "Some", 4);
            Wire dest = frame(l, rt);
            copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
            unsigned end = label();
            Wire test = cmp(CC_EQ, tag(l, a), num(some_v));
            branch(OP_BRZ, test, end);
            if (ed->variants[some_v].has_payload) {
                Type pt = variant_type(&ed->variants[some_v]);
                Value inner = fetch(l, pt, a.w,
                                    (int)layout(l, a.type).offsets[0]);
                if (pt.kind == rt.kind && pt.id == rt.id) {
                    copy_bytes(dest, inner.w, layout(l, rt).size);
                } else if (rnone >= 0 && rsome >= 0) {
                    Wire ist = cmp(CC_EQ, tag(l, inner), num(rsome));
                    unsigned keep = label();
                    branch(OP_BRNZ, ist, keep);
                    tag_store(l, dest, rt, num(rnone));
                    jump(end);
                    mark(keep);
                    copy_bytes(dest, inner.w, layout(l, rt).size);
                }
            }
            mark(end);
            return value(rt, dest);
        }
    }
    if ((named(name, len, "as_ref") || named(name, len, "as_mut")) && !list->count) {
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count && rt.id != a.type.id) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int src_some = rs_find_enum_variant(ed, "Some", 4);
            int dst_some = rs_find_enum_variant(red, "Some", 4);
            int dst_none = rs_find_enum_variant(red, "None", 4);
            if (src_some >= 0 && dst_some >= 0 && dst_none >= 0 &&
                record(l, a.type)) {
                Wire dest = frame(l, rt);
                Wire test = cmp(CC_EQ, tag(l, a), num(src_some));
                unsigned have = label(), end = label();
                tag_store(l, dest, rt, num(dst_none));
                branch(OP_BRZ, test, end);
                mark(have);
                tag_store(l, dest, rt, num(dst_some));
                Layout al = layout(l, a.type);
                Type dst_pt = variant_type(&red->variants[dst_some]);
                Type src_pt = variant_type(&ed->variants[src_some]);
                if (src_pt.kind == RS_TY_SLICE) {
                    /* Slice payloads are fat pairs in both slots:
                     * copy the pair itself (storing only the slot
                     * address would leave the hi word garbage). */
                    Value pv = fetch(l, src_pt, a.w, (int)al.offsets[0]);
                    put(l, dest, layout(l, rt).offsets[0],
                        convert(l, dst_pt, pv));
                } else {
                    put(l, dest, layout(l, rt).offsets[0],
                        value(dst_pt, offset(a.w, al.offsets[0])));
                }
                mark(end);
                return value(rt, dest);
            }
        }
        return a;
    }
    if ((named(name, len, "is_some_and") || named(name, len, "is_ok_and")) &&
        list->count == 1) {
        const RsExpr *fn_e = list->items[0];
        if (fn_e && fn_e->kind == RS_EXPR_VAR) {
            int fid = -1;
            for (size_t k = 0; k < l->mod->fn_count; k++) {
                if (rs_slice_eq(l->mod->fns[k].name, l->mod->fns[k].name_len, fn_e->u.var.name, fn_e->u.var.len)) {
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
                return get(l, result);
            }
        }
    }
    if ((named(name, len, "ok_or") || named(name, len, "ok_or_else")) &&
        list->count == 1 && ok >= 0 && RS_STR_EQ(ed->variants[ok].name, ed->variants[ok].name_len, "Some")) {
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int rok = rs_find_enum_variant(red, "Ok", 2);
            int rerr = rs_find_enum_variant(red, "Err", 3);
            if (rok >= 0 && rerr >= 0) {
                Binding result = temporary(l, rt);
                unsigned some_lbl = label(), end = label();
                branch(OP_BRNZ, cmp(CC_EQ, tag(l, a), num(ok)), some_lbl);
                Type errpt = variant_type(&red->variants[rerr]);
                Value errv;
                if (named(name, len, "ok_or")) {
                    errv = convert(l, errpt, args[0]);
                } else {
                    int fid = find_fn_idx(l->mod, list->items[0]);
                    if (fid >= 0) {
                        Wire noargs[2];
                        errv = call_fn_value(l, fid, errpt, noargs, 0);
                    } else {
                        errv = default_value(l, errpt);
                    }
                }
                Wire edest = frame(l, rt);
                tag_store(l, edest, rt, num(rerr));
                put(l, edest, layout(l, rt).offsets[0], errv);
                set(l, result, value(rt, edest));
                jump(end);
                mark(some_lbl);
                Value pv = payload(l, a, ok);
                Wire odest = frame(l, rt);
                tag_store(l, odest, rt, num(rok));
                Type okpt = variant_type(&red->variants[rok]);
                put(l, odest, layout(l, rt).offsets[0], convert(l, okpt, pv));
                set(l, result, value(rt, odest));
                mark(end);
                return get(l, result);
            }
        }
    }
    if (named(name, len, "map_err") && list->count == 1) {
        int fid = find_fn_idx(l->mod, list->items[0]);
        const RsExpr *fe = list->items[0];
        bool path_conv = fe && fe->kind == RS_EXPR_PATH && !fe->u.path.is_call &&
                         fe->u.path.type_name && fe->u.path.member &&
                         (lower_path_is_ident(fe->u.path.type_name,
                                              fe->u.path.type_len, "PathBuf") ||
                          lower_path_is_ident(fe->u.path.type_name,
                                              fe->u.path.type_len, "OsString") ||
                          lower_path_is_ident(fe->u.path.type_name,
                                              fe->u.path.type_len, "Path") ||
                          lower_path_is_ident(fe->u.path.type_name,
                                              fe->u.path.type_len, "OsStr") ||
                          lower_path_is_ident(fe->u.path.type_name,
                                              fe->u.path.type_len, "String")) &&
                         (named(fe->u.path.member, fe->u.path.member_len, "from") ||
                          named(fe->u.path.member, fe->u.path.member_len, "new") ||
                          named(fe->u.path.member, fe->u.path.member_len, "from_bytes"));
        bool placeholder = fe && fe->kind == RS_EXPR_DEFAULT;
        int err_v = rs_find_enum_variant(ed, "Err", 3);
        Type rt = expr_type(e);
        if ((fid >= 0 || path_conv || placeholder) && ok >= 0 && err_v >= 0 &&
            rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int rok = rs_find_enum_variant(red, "Ok", 2);
            if (rok < 0) rok = rs_find_enum_variant(red, "Some", 4);
            int rerr = rs_find_enum_variant(red, "Err", 3);
            if (rok >= 0 && rerr >= 0) {
                Binding result = temporary(l, rt);
                Wire test = cmp(CC_EQ, tag(l, a), num(ok));
                unsigned good = label(), map_err_lbl = label(), end = label();
                branch(OP_BRNZ, test, good);
                mark(map_err_lbl);
                Value ev = payload(l, a, err_v);
                Type closure_ret = variant_type(&red->variants[rerr]);
                Value mapped;
                if (fid >= 0) {
                    Wire argv[2];
                    unsigned n = 0;
                    argv[n++] = ev.w;
                    if (pair(ev.type)) argv[n++] = ev.hi;
                    mapped = call_fn_value(l, fid, closure_ret, argv, n);
                } else {
                    mapped = convert(l, closure_ret, ev);
                }
                Wire dest = frame(l, rt);
                tag_store(l, dest, rt, num(rerr));
                put(l, dest, layout(l, rt).offsets[0],
                    convert(l, closure_ret, mapped));
                set(l, result, value(rt, dest));
                jump(end);
                mark(good);
                Value okp = payload(l, a, ok);
                Type ok_dst = variant_type(&red->variants[rok]);
                Wire odest = frame(l, rt);
                tag_store(l, odest, rt, num(rok));
                put(l, odest, layout(l, rt).offsets[0],
                    convert(l, ok_dst, okp));
                set(l, result, value(rt, odest));
                mark(end);
                return get(l, result);
            }
        }
    }
    if (named(name, len, "unwrap_or_else") && list->count == 1) {
        const RsExpr *fn_e = list->items[0];
        if (fn_e && fn_e->kind == RS_EXPR_VAR) {
            int fid = -1;
            for (size_t k = 0; k < l->mod->fn_count; k++) {
                if (rs_slice_eq(l->mod->fns[k].name, l->mod->fns[k].name_len, fn_e->u.var.name, fn_e->u.var.len)) {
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
                Wire noargs[2];
                unsigned nargs = 0;
                int err_v = rs_find_enum_variant(ed, "Err", 3);
                if (ok >= 0 && RS_STR_EQ(ed->variants[ok].name, ed->variants[ok].name_len, "Ok") && err_v >= 0) {
                    Value ev = payload(l, a, err_v);
                    noargs[nargs++] = ev.w;
                    if (pair(ev.type)) noargs[nargs++] = ev.hi;
                }
                set(l, result, call_fn_value(l, fid, t, noargs, nargs));
                jump(end);
                mark(good);
                set(l, result, payload(l, a, ok));
                mark(end);
                return get(l, result);
            }
        }
    }
    if (named(name, len, "map_or_else") && list->count == 2) {
        int fid_map = find_fn_idx(l->mod, list->items[1]);
        int fid_def = find_fn_idx(l->mod, list->items[0]);
        if (fid_map >= 0) {
            Wire test = cmp(CC_EQ, tag(l, a), num(ok));
            Type t = expr_type(e);
            Binding result = temporary(l, t);
            unsigned good = label(), end = label();
            branch(OP_BRNZ, test, good);
            Wire dargs[2];
            unsigned dn = 0;
            int err_v = rs_find_enum_variant(ed, "Err", 3);
            if (ok >= 0 &&
                RS_STR_EQ(ed->variants[ok].name, ed->variants[ok].name_len, "Ok") &&
                err_v >= 0) {
                Value ev = payload(l, a, err_v);
                dargs[dn++] = ev.w;
                if (pair(ev.type)) dargs[dn++] = ev.hi;
            }
            Value dv = fid_def >= 0
                ? call_fn_value(l, fid_def, t, dargs, dn)
                : default_value(l, t);
            set(l, result, convert(l, t, dv));
            jump(end);
            mark(good);
            Value pv = payload(l, a, ok);
            Wire argv[2];
            unsigned n = 0;
            argv[n++] = pv.w;
            if (pair(pv.type)) argv[n++] = pv.hi;
            set(l, result, call_fn_value(l, fid_map, t, argv, n));
            mark(end);
            return get(l, result);
        }
    }
    if (named(name, len, "map_or") && list->count == 2) {
        const RsExpr *fn_e = list->items[1];
        if (fn_e && fn_e->kind == RS_EXPR_VAR) {
            int fid = -1;
            for (size_t k = 0; k < l->mod->fn_count; k++) {
                if (rs_slice_eq(l->mod->fns[k].name, l->mod->fns[k].name_len, fn_e->u.var.name, fn_e->u.var.len)) {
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
                return get(l, result);
            }
        }
    }
    if (named(name, len, "map") && list->count == 1) {
        int fid = find_fn_idx(l->mod, list->items[0]);
        Type rt = expr_type(e);
        if (fid < 0 && list->items[0] &&
            list->items[0]->kind == RS_EXPR_PATH &&
            rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int r_none = rs_find_enum_variant(red, "None", 4);
            int r_some = rs_find_enum_variant(red, "Some", 4);
            int r_ok = rs_find_enum_variant(red, "Ok", 2);
            int r_err = rs_find_enum_variant(red, "Err", 3);
            bool result_map = r_some < 0 && r_ok >= 0;
            int out_v = result_map ? r_ok : r_some;
            int miss_v = result_map ? r_err : r_none;
            if (out_v >= 0 && miss_v >= 0) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Wire dest = frame(l, rt);
                Wire test = cmp(CC_EQ, tag(l, a), num(ok));
                unsigned good = label(), end = label();
                branch(OP_BRNZ, test, good);
                tag_store(l, dest, rt, num(miss_v));
                jump(end);
                mark(good);
                Type pt = variant_type(&red->variants[out_v]);
                Value pv = payload(l, a, ok);
                Value mapped = default_value(l, pt);
                const RsExpr *ctor = list->items[0];
                if (pt.kind == RS_TY_ENUM && pt.id >= 0 &&
                    (size_t)pt.id < l->mod->enum_count &&
                    ctor && ctor->kind == RS_EXPR_PATH &&
                    ctor->u.path.member && ctor->u.path.member_len > 0) {
                    const RsEnumDef *med = &l->mod->enums[pt.id];
                    int mv = rs_find_enum_variant(med, ctor->u.path.member,
                                                  ctor->u.path.member_len);
                    if (mv >= 0 && !med->variants[mv].is_struct_variant) {
                        Wire md = frame(l, pt);
                        copy_bytes(md, WIRE_NONE, layout(l, pt).size);
                        tag_store(l, md, pt, num(mv));
                        if (med->variants[mv].has_payload) {
                            Type mpt = variant_type(&med->variants[mv]);
                            put(l, md, (int)layout(l, pt).offsets[0],
                                convert(l, mpt, pv));
                        }
                        mapped = value(pt, md);
                    }
                }
                tag_store(l, dest, rt, num(out_v));
                put(l, dest, layout(l, rt).offsets[0], mapped);
                mark(end);
                return value(rt, dest);
            }
        }
        if (fid >= 0) {
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int r_none = rs_find_enum_variant(red, "None", 4);
            int r_some = rs_find_enum_variant(red, "Some", 4);
            int r_ok = rs_find_enum_variant(red, "Ok", 2);
            int r_err = rs_find_enum_variant(red, "Err", 3);
            bool result_map = r_some < 0 && r_ok >= 0;
            int out_v = result_map ? r_ok : r_some;
            int miss_v = result_map ? r_err : r_none;
            Wire dest = frame(l, rt);
            Wire test = cmp(CC_EQ, tag(l, a), num(ok));
            unsigned good = label(), end = label();
            branch(OP_BRNZ, test, good);
            if (result_map) {
                int lerr = rs_find_enum_variant(ed, "Err", 3);
                tag_store(l, dest, rt, num(miss_v));
                if (lerr >= 0) {
                    Value ev = payload(l, a, lerr);
                    Type rpt = variant_type(&red->variants[miss_v]);
                    put(l, dest, layout(l, rt).offsets[0],
                        convert(l, rpt, ev));
                }
            } else {
                tag_store(l, dest, rt, num(miss_v));
            }
            jump(end);
            mark(good);
            Value pv = payload(l, a, ok);
            Wire argv[2];
            unsigned n = 0;
            argv[n++] = pv.w;
            if (pair(pv.type)) argv[n++] = pv.hi;
            Type pt = variant_type(&red->variants[out_v]);
            Value mapped = call_fn_value(l, fid, pt, argv, n);
            tag_store(l, dest, rt, num(out_v));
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
            int src_err = rs_find_enum_variant(ed, "Err", 3);
            bool src_result = rs_find_enum_variant(ed, "Some", 4) < 0 &&
                              ok >= 0 && src_err >= 0;
            Binding result = temporary(l, rt);
            Wire test = cmp(CC_EQ, tag(l, a), num(ok));
            unsigned good = label(), end = label();
            branch(OP_BRNZ, test, good);
            Wire nd = frame(l, rt);
            if (src_result) {
                int r_err = rs_find_enum_variant(red, "Err", 3);
                if (r_err >= 0) {
                    tag_store(l, nd, rt, num(r_err));
                    Value ev = payload(l, a, src_err);
                    Type rpt = variant_type(&red->variants[r_err]);
                    put(l, nd, layout(l, rt).offsets[0], convert(l, rpt, ev));
                } else {
                    tag_store(l, nd, rt, num(r_none));
                }
            } else {
                tag_store(l, nd, rt, num(r_none));
            }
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
            return get(l, result);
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
            tag_store(l, nd, rt, num(rnone));
            set(l, result, value(rt, nd));
        } else {
            int lerr = rs_find_enum_variant(ed, "Err", 3);
            int rerr = rs_find_enum_variant(red, "Err", 3);
            if (lerr >= 0 && rerr >= 0) {
                Wire nd = frame(l, rt);
                tag_store(l, nd, rt, num(rerr));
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
        return get(l, result);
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
        set(l, result, convert(l, rt, a));
        mark(end);
        return get(l, result);
    }
    if (named(name, len, "or_else") && list->count == 1) {
        int fid = find_fn_idx(l->mod, list->items[0]);
        if (fid >= 0) {
            Type rt = expr_type(e);
            Binding result = temporary(l, rt);
            Wire test = cmp(CC_EQ, tag(l, a), num(ok));
            unsigned good = label(), end = label();
            branch(OP_BRNZ, test, good);
            Wire argv[2];
            unsigned n = 0;
            int err_v = rs_find_enum_variant(ed, "Err", 3);
            if (ok >= 0 && RS_STR_EQ(ed->variants[ok].name, ed->variants[ok].name_len, "Ok") && err_v >= 0) {
                Value ev = payload(l, a, err_v);
                argv[n++] = ev.w;
                if (pair(ev.type)) argv[n++] = ev.hi;
            }
            set(l, result, call_fn_value(l, fid, rt, argv, n));
            jump(end);
            mark(good);
            set(l, result, a);
            mark(end);
            return get(l, result);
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
            tag_store(l, nd, rt, num(none_v));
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
            return get(l, result);
        }
    }
    if ((named(name, len, "unwrap") && !list->count) ||
        (named(name, len, "unwrap_unchecked") && !list->count) ||
        (named(name, len, "expect") && list->count == 1)) {
        Wire test = cmp(CC_EQ, tag(l, a), num(ok));
        unsigned good = label();
        branch(OP_BRNZ, test, good);
        fail(l, e->span.line);
        mark(good);
        return payload(l, a, ok);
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
        return get(l, result);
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
        tag_store(l, dest, rt, num(r_none));
        jump(end);
        mark(good);
        tag_store(l, dest, rt, num(r_some));
        put(l, dest, layout(l, rt).offsets[0], payload(l, a, ok));
        mark(end);
        return value(rt, dest);
    }
    if ((named(name, len, "unwrap_err") || named(name, len, "unwrap_err_unchecked") ||
         named(name, len, "expect_err")) &&
        (named(name, len, "expect_err") ? list->count == 1 : list->count == 0)) {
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
    if (RS_STR_PREFIX(name, len, "is_")) {
        if (named(name, len, "is_none") || named(name, len, "is_err")) test = op1(OP_LNOT, test);
        return value(scalar(RS_TY_BOOL), test);
    }
    if (!list->count) {
        unsigned good0 = label();
        branch(OP_BRNZ, test, good0);
        fail(l, e->span.line);
        mark(good0);
        return payload(l, a, ok);
    }
    Type t = expr_type(e);
    Value fallback9 = args[0];
    {
        /* Fallback is a bare unit variant through a reference
         * (`unwrap_or(&None)`): the argument evaluated to an
         * unresolved scalar default, so materialize a tagged frame
         * of the result's pointee enum type from the variant name. */
        const RsExpr *ae9 = list->items[0];
        const RsExpr *inner9 = ae9 && ae9->kind == RS_EXPR_BORROW
                                   ? ae9->u.borrow.expr : ae9;
        const char *vn9 = NULL;
        size_t vl9 = 0;
        if (inner9 && inner9->kind == RS_EXPR_VAR) {
            vn9 = inner9->u.var.name;
            vl9 = inner9->u.var.len;
        } else if (inner9 && inner9->kind == RS_EXPR_PATH &&
                   !inner9->u.path.is_call && inner9->u.path.member) {
            vn9 = inner9->u.path.member;
            vl9 = inner9->u.path.member_len;
        }
        if (vn9 && t.kind == RS_TY_PTR && t.id >= 0 &&
            (size_t)t.id < l->mod->ptr_count &&
            l->mod->ptrs[t.id].elem_type == RS_TY_ENUM &&
            l->mod->ptrs[t.id].elem_struct_id >= 0 &&
            (size_t)l->mod->ptrs[t.id].elem_struct_id < l->mod->enum_count &&
            (rs_type_is_unresolved(args[0].type.kind) ||
             (args[0].type.kind == RS_TY_PTR && args[0].type.id >= 0 &&
              (size_t)args[0].type.id < l->mod->ptr_count &&
              rs_type_is_unresolved(
                  l->mod->ptrs[args[0].type.id].elem_type)))) {
            Type pt9 = type(RS_TY_ENUM, l->mod->ptrs[t.id].elem_struct_id);
            const RsEnumDef *ed9 = &l->mod->enums[pt9.id];
            int vid9 = rs_find_enum_variant(ed9, vn9, vl9);
            if (vid9 >= 0 && ed9->has_any_payload &&
                !ed9->variants[vid9].has_payload) {
                Wire dest9 = frame(l, pt9);
                copy_bytes(dest9, WIRE_NONE, layout(l, pt9).size);
                tag_store(l, dest9, pt9, num(vid9));
                fallback9 = value(t, dest9);
            }
        }
    }
    /* Select payload vs fallback with mux instead of a result frame:
     * the receiver frame is always valid, so fetching the payload
     * unconditionally is safe, and a frame copy here made the x64
     * codegen reuse the frame-address register for a tag constant. */
    {
        Value fb9 = convert(l, t, fallback9);
        Value pv9 = payload(l, a, ok);
        if (pair(t))
            return (Value){t, mux(test, pv9.w, fb9.w),
                           mux(test, pv9.hi, fb9.hi)};
        return value(t, mux(test, pv9.w, fb9.w));
    }
}

static Value pattern_deref(Lower *l, Value subject) {
    if (subject.type.kind == RS_TY_PTR && subject.type.id >= 0 &&
        (size_t)subject.type.id < l->mod->ptr_count) {
        const RsPtrDef *pd = &l->mod->ptrs[subject.type.id];
        Type pt = type(pd->elem_type, pd->elem_struct_id);
        return fetch(l, pt, subject.w, 0);
    }
    return subject;
}

static Value pattern_subject(Lower *l, Value subject, const RsExpr *lo) {
    if (lo && lo->kind != RS_EXPR_VAR &&
        lo->kind != RS_EXPR_AT_PATTERN &&
        lo->kind != RS_EXPR_BORROW &&
        subject.type.kind == RS_TY_PTR && subject.type.id >= 0 &&
        (size_t)subject.type.id < l->mod->ptr_count) {
        const RsPtrDef *pd = &l->mod->ptrs[subject.type.id];
        if (pd->elem_type == RS_TY_ENUM || pd->elem_type == RS_TY_STRUCT)
            return pattern_deref(l, subject);
    }
    return subject;
}

static Wire slice_value_eq_literal(Lower *l, Value subject, Value lit) {
    Wire sw = WIRE_NONE, sl = WIRE_NONE;
    {
        Type vst, vet;
        Wire vd, vl;
        if (lower_slice_view(l, subject, &vst, &vd, &vl, &vet)) {
            sw = vd;
            sl = vl;
        }
    }
    if (sw != WIRE_NONE) {
        /* viewed as bytes above */
    } else if (subject.type.kind == RS_TY_SLICE) {
        sw = subject.w;
        sl = subject.hi;
    } else if (subject.type.kind == RS_TY_ARRAY) {
        sw = subject.w;
        sl = num((int64_t)subject.type.len);
    } else {
        Wire pw = subject.w;
        /* A String is a handle to its bytes, not the bytes themselves. */
        if (subject.type.kind == RS_TY_STRUCT && subject.type.id >= 0 &&
            (size_t)subject.type.id < l->mod->struct_count &&
            lower_container_name_starts(l->mod->structs[subject.type.id].name,
                                        l->mod->structs[subject.type.id].name_len,
                                        "String"))
            pw = load(scalar(RS_TY_PTR), subject.w, 0);
        Wire args[2] = { pw, lit.w };
        Wire diff = call(l, true, runtime_strcmp(), scalar(RS_TY_I32), args, 2);
        return cmp(CC_EQ, diff, num(0));
    }
    Wire ll = lit.hi != WIRE_NONE ? lit.hi : num(0);
    Binding idx = temporary(l, scalar(RS_TY_USIZE));
    set(l, idx, value(scalar(RS_TY_USIZE), num(0)));
    Binding res = temporary(l, scalar(RS_TY_BOOL));
    set(l, res, value(scalar(RS_TY_BOOL), cmp(CC_EQ, sl, ll)));
    unsigned loop = label(), mismatch = label(), done = label();
    branch(OP_BRZ, cmp(CC_EQ, sl, ll), done);
    mark(loop);
    branch(OP_BRNZ, cmp(CC_GE, get(l, idx).w, ll), done);
    Wire i = get(l, idx).w;
    Wire sb = load(scalar(RS_TY_U8), op2(OP_ADD, sw, i), 0);
    Wire lb = load(scalar(RS_TY_U8), op2(OP_ADD, lit.w, i), 0);
    branch(OP_BRZ, cmp(CC_EQ, sb, lb), mismatch);
    set(l, idx, value(scalar(RS_TY_USIZE), op2(OP_ADD, i, num(1))));
    jump(loop);
    mark(mismatch);
    set(l, res, value(scalar(RS_TY_BOOL), num(0)));
    mark(done);
    return get(l, res).w;
}

static bool pattern_is_const_var(const RsModule *mod, const RsExpr *e) {
    return e && e->kind == RS_EXPR_VAR &&
           rs_find_const(mod, e->u.var.name, e->u.var.len) >= 0;
}

/* A subpattern VAR is a binding only when it is neither a const nor a
 * unit variant of the expected type (e.g. `None` inside `Some(None)`,
 * or a bare direction variant in a struct field). */
static bool pattern_is_rest_marker(const RsExpr *el) {
    return el && el->kind == RS_EXPR_RANGE &&
           !el->u.range_expr.lo && !el->u.range_expr.hi &&
           !el->u.range_expr.inclusive;
}

static bool pattern_arg_is_binding(Lower *l, const RsExpr *arg, Type subj_t) {
    if (!arg || arg->kind != RS_EXPR_VAR ||
        pattern_is_const_var(l->mod, arg))
        return false;
    if (subj_t.kind == RS_TY_ENUM && subj_t.id >= 0 &&
        (size_t)subj_t.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[subj_t.id];
        int vid = rs_find_enum_variant(ed, arg->u.var.name, arg->u.var.len);
        if (vid >= 0 && !ed->variants[vid].has_payload) return false;
        return true;
    }
    if (arg->u.var.len > 0 && arg->u.var.name[0] >= 'A' &&
        arg->u.var.name[0] <= 'Z') {
        for (size_t ei = 0; ei < l->mod->enum_count; ei++) {
            int vid = rs_find_enum_variant(&l->mod->enums[ei],
                                           arg->u.var.name, arg->u.var.len);
            if (vid >= 0 && !l->mod->enums[ei].variants[vid].has_payload)
                return false;
        }
    }
    return true;
}

static Wire pattern_value(Lower *l, Value subject, const RsExpr *lo) {
    if (!lo) return num(1);
    /* A diverging subject (`match (return) { .. }`) never actually
     * reaches the comparison; treat every pattern as matching
     * rather than comparing a VOID value against the pattern. */
    if (subject.type.kind == RS_TY_VOID) return num(1);
    if (lo->kind == RS_EXPR_TUPLE_LIT && lo->u.tuple_lit.elems.count == 0)
        return num(1);
    if (lo->kind == RS_EXPR_BINARY &&
        lo->u.binary.op == RS_BIN_BITOR)
        return op2(OP_OR, pattern_value(l, subject, lo->u.binary.lhs),
                   pattern_value(l, subject, lo->u.binary.rhs));
    if (lo->kind == RS_EXPR_BORROW)
        return pattern_value(l, pattern_deref(l, subject), lo->u.borrow.expr);
    subject = pattern_subject(l, subject, lo);
    if (lo->kind == RS_EXPR_AT_PATTERN)
        return pattern_value(l, subject, lo->u.at_pattern.subpat);
    if (lo->kind == RS_EXPR_RANGE) {
        Wire test = num(1);
        if (lo->u.range_expr.lo) {
            Value lov = expression(l, lo->u.range_expr.lo);
            test = op2(OP_AND, test, binary(l, RS_BIN_GE, subject, lov).w);
        }
        if (lo->u.range_expr.hi) {
            Value hiv = expression(l, lo->u.range_expr.hi);
            test = op2(OP_AND, test,
                       binary(l, lo->u.range_expr.inclusive ? RS_BIN_LE : RS_BIN_LT,
                              subject, hiv).w);
        }
        return test;
    }
    if (lo->kind == RS_EXPR_VAR && !pattern_is_const_var(l->mod, lo)) {
        /* `&None` parses as a VAR: a name matching a unit variant of the
         * (possibly pointed-to) enum subject is a variant test. */
        Value esubj = subject;
        if (esubj.type.kind == RS_TY_PTR && esubj.type.id >= 0 &&
            (size_t)esubj.type.id < l->mod->ptr_count &&
            l->mod->ptrs[esubj.type.id].elem_type == RS_TY_ENUM)
            esubj = pattern_deref(l, esubj);
        if (esubj.type.kind == RS_TY_ENUM && esubj.type.id >= 0 &&
            (size_t)esubj.type.id < l->mod->enum_count) {
            const RsEnumDef *eed = &l->mod->enums[esubj.type.id];
            int evid = rs_find_enum_variant(eed, lo->u.var.name, lo->u.var.len);
            if (evid >= 0)
                return cmp(CC_EQ, tag(l, esubj), num(evid));
        } else if (lo->u.var.len > 0 && lo->u.var.name[0] >= 'A' &&
                   lo->u.var.name[0] <= 'Z') {
            for (size_t ei2 = 0; ei2 < l->mod->enum_count; ei2++) {
                int evid2 = rs_find_enum_variant(&l->mod->enums[ei2],
                                                 lo->u.var.name, lo->u.var.len);
                if (evid2 >= 0) {
                    Wire tagw3;
                    if (subject.type.kind == RS_TY_PTR ||
                        subject.type.kind == RS_TY_STRUCT ||
                        subject.type.kind == RS_TY_ARRAY ||
                        subject.type.kind == RS_TY_TUPLE)
                        tagw3 = tag(l, value(type(RS_TY_ENUM, ei2), subject.w));
                    else
                        tagw3 = op2(OP_AND, subject.w,
                                    num((int64_t)0xffffffffLL));
                    return cmp(CC_EQ, tagw3, num(evid2));
                }
            }
        }
        return num(1);
    }
    if (lo->kind == RS_EXPR_PATH && subject.type.kind != RS_TY_ENUM) {
        /* Unresolved pointee type (e.g. `&x` where x: Option<_> has no
         * payload to infer from): resolve the enum from the pattern's
         * type name and test the raw tag word. */
        int eid2 = -1;
        if (lo->u.path.type_name && lo->u.path.member) {
            eid2 = rs_find_enum(l->mod, lo->u.path.type_name, lo->u.path.type_len);
            if (eid2 < 0) {
                size_t cut2 = lo->u.path.type_len;
                for (size_t ci2 = 0; ci2 + 1 < lo->u.path.type_len; ci2++)
                    if (lo->u.path.type_name[ci2] == '_' &&
                        lo->u.path.type_name[ci2 + 1] == '_') { cut2 = ci2; break; }
                if (cut2 < lo->u.path.type_len)
                    eid2 = rs_find_enum(l->mod, lo->u.path.type_name, cut2);
            }
        }
        if (eid2 >= 0) {
            const RsEnumDef *ed2 = &l->mod->enums[eid2];
            int vid2 = rs_find_enum_variant(ed2, lo->u.path.member,
                                            lo->u.path.member_len);
            if (vid2 >= 0) {
                Wire tagw2;
                if (subject.type.kind == RS_TY_PTR ||
                    subject.type.kind == RS_TY_STRUCT ||
                    subject.type.kind == RS_TY_ARRAY ||
                    subject.type.kind == RS_TY_TUPLE)
                    tagw2 = tag(l, value(type(RS_TY_ENUM, eid2), subject.w));
                else
                    tagw2 = op2(OP_AND, subject.w, num((int64_t)0xffffffffLL));
                return cmp(CC_EQ, tagw2, num(vid2));
            }
        }
        return num(1);
    }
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
                    unsigned fid = f->index;
                    if (fid >= psd->field_count) continue;
                    Type ft = field_type(&psd->fields[fid]);
                    if (pattern_arg_is_binding(l, f->value, ft)) continue;
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[fid]);
                    Wire cond = pattern_value(l, fv, f->value);
                    test = op2(OP_AND, test, cond);
                }
            } else if (lo->u.path.is_call) {
                for (size_t i = 0; i < lo->u.path.args.count && i < psd->field_count; i++) {
                    const RsExpr *el = lo->u.path.args.items[i];
                    Type ft = field_type(&psd->fields[i]);
                    if (pattern_arg_is_binding(l, el, ft)) continue;
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[i]);
                    Wire cond = pattern_value(l, fv, el);
                    test = op2(OP_AND, test, cond);
                }
            }
        } else if (lo->u.path.is_call && lo->u.path.args.count == 1 &&
                   !pattern_arg_is_binding(l, lo->u.path.args.items[0], variant_type(ev))) {
            Type pt = variant_type(ev);
            if (pt.kind != RS_TY_VOID && !rs_type_is_unresolved(pt.kind) &&
                !(pt.kind == RS_TY_TUPLE && pt.id < 0)) {
                Value pv = fetch(l, pt, subject.w,
                                 layout(l, subject.type).offsets[0]);
                Wire cond = pattern_value(l, pv, lo->u.path.args.items[0]);
                test = op2(OP_AND, test, cond);
            }
        }
        return test;
    }
    if (lo->kind == RS_EXPR_STRUCT_LIT && subject.type.kind == RS_TY_STRUCT) {
        Layout sr = layout(l, subject.type);
        const RsStructDef *psd = &l->mod->structs[subject.type.id];
        Wire test = num(1);
        for (size_t i = 0; i < lo->u.struct_lit.field_count; i++) {
            const RsFieldInit *f = &lo->u.struct_lit.fields[i];
            unsigned fid = f->index;
            if (fid >= psd->field_count) continue;
            Type ft = field_type(&psd->fields[fid]);
            if (pattern_arg_is_binding(l, f->value, ft)) continue;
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
            Type ft = tuple_elem_type(td, i);
            if (pattern_arg_is_binding(l, el, ft)) continue;
            Value fv = fetch(l, ft, subject.w, r.offsets[i]);
            Wire cond = pattern_value(l, fv, el);
            test = op2(OP_AND, test, cond);
        }
        return test;
    }
    if (lo->kind == RS_EXPR_STR || lo->kind == RS_EXPR_BSTR) {
        Value lit = expression(l, lo);
        return slice_value_eq_literal(l, subject, lit);
    }
    if (lo->kind == RS_EXPR_PATH && lo->u.path.is_call)
        return num(1);
    if (lo->kind == RS_EXPR_VAR && pattern_is_const_var(l->mod, lo) &&
        subject.type.kind == RS_TY_ENUM && subject.type.id >= 0 &&
        (size_t)subject.type.id < l->mod->enum_count) {
        /* Const enum subpattern (e.g. `Some(NONE)`): comparing against
         * the materialized const value mistypes the payload when the
         * const's enum instance differs from the subject's. Compare
         * structurally through the const initializer instead. */
        int ci9 = rs_find_const(l->mod, lo->u.var.name, lo->u.var.len);
        const RsExpr *init9 = ci9 >= 0 ? l->mod->consts[ci9].value : NULL;
        while (init9 && init9->kind == RS_EXPR_BORROW)
            init9 = init9->u.borrow.expr;
        if (init9 && init9->kind == RS_EXPR_PATH && init9->u.path.member) {
            const RsEnumDef *ed9 = &l->mod->enums[subject.type.id];
            int vid9 = rs_find_enum_variant(ed9, init9->u.path.member,
                                            init9->u.path.member_len);
            if (vid9 >= 0) {
                Wire test9 = cmp(CC_EQ, tag(l, subject), num(vid9));
                const RsEnumVariant *ev9 = &ed9->variants[vid9];
                if (ev9->has_payload && init9->u.path.is_call &&
                    init9->u.path.args.count == 1) {
                    Type pt9 = variant_type(ev9);
                    if (pt9.kind != RS_TY_VOID &&
                        !rs_type_is_unresolved(pt9.kind)) {
                        Value pv9 = fetch(l, pt9, subject.w,
                                          layout(l, subject.type).offsets[0]);
                        Wire cond9 = pattern_value(
                            l, pv9, init9->u.path.args.items[0]);
                        test9 = op2(OP_AND, test9, cond9);
                    }
                }
                return test9;
            }
        }
    }
    if (lo->kind == RS_EXPR_VAR && pattern_is_const_var(l->mod, lo)) {
        /* Const patterns compare structurally through the const
         * initializer: materializing the const value can mistype it
         * (UNKNOWN) when its type instance differs from the subject's. */
        int ci8 = rs_find_const(l->mod, lo->u.var.name, lo->u.var.len);
        const RsExpr *init8 = ci8 >= 0 ? l->mod->consts[ci8].value : NULL;
        while (init8 && init8->kind == RS_EXPR_BORROW)
            init8 = init8->u.borrow.expr;
        if (init8 && init8 != lo) return pattern_value(l, subject, init8);
    }
    Value lower = expression(l, lo);
    if (subject.type.kind == RS_TY_PTR && subject.type.id >= 0 &&
        (size_t)subject.type.id < l->mod->ptr_count &&
        l->mod->ptrs[subject.type.id].elem_type == RS_TY_STRUCT)
        subject = pattern_deref(l, subject);
    return binary(l, RS_BIN_EQ, subject, lower).w;
}

static int s_pattern_ref_depth;

static void bind_pattern_value(Lower *l, Value subject, bool is_mut,
                               const char *name, size_t name_len) {
    if (named(name, name_len, "_")) return;
    if (is_mut || record(l, subject.type)) {
        /* By-value bindings snapshot record values: aliasing the
         * subject frame would let later assignment to the source
         * local (match-reassign) leak into the binding. */
        Binding b = temporary(l, subject.type);
        set(l, b, subject);
        /* By-value pattern bindings own the snapshot (subject is
         * moved by the match); ref-mode bindings borrow. Owned
         * bindings drop at arm end via match cleanup. */
        bind(l, b, s_pattern_ref_depth == 0, true, name, name_len);
    } else {
        bind(l, direct(subject), false, true, name, name_len);
    }
}

static void bind_pattern_default(Lower *l, const RsExpr *lo) {
    if (!lo) return;
    Value dv = value(scalar(RS_TY_UNKNOWN), num(0));
    if (lo->kind == RS_EXPR_VAR) {
        bind_pattern_value(l, dv, lo->binding_mut, lo->u.var.name,
                           lo->u.var.len);
        return;
    }
    if (lo->kind == RS_EXPR_BORROW) {
        bind_pattern_default(l, lo->u.borrow.expr);
        return;
    }
    if (lo->kind == RS_EXPR_AT_PATTERN) {
        bind_pattern_value(l, dv, lo->u.at_pattern.is_mut || lo->binding_mut,
                           lo->u.at_pattern.name, lo->u.at_pattern.name_len);
        bind_pattern_default(l, lo->u.at_pattern.subpat);
        return;
    }
    if (lo->kind == RS_EXPR_TUPLE_LIT) {
        for (size_t i = 0; i < lo->u.tuple_lit.elems.count; i++)
            bind_pattern_default(l, lo->u.tuple_lit.elems.items[i]);
        return;
    }
    if (lo->kind == RS_EXPR_ARRAY_LIT) {
        for (size_t i = 0; i < lo->u.array_lit.elems.count; i++)
            bind_pattern_default(l, lo->u.array_lit.elems.items[i]);
        return;
    }
    if (lo->kind == RS_EXPR_STRUCT_LIT) {
        for (size_t i = 0; i < lo->u.struct_lit.field_count; i++)
            bind_pattern_default(l, lo->u.struct_lit.fields[i].value);
        return;
    }
    if (lo->kind == RS_EXPR_PATH && lo->u.path.is_call) {
        for (size_t i = 0; i < lo->u.path.args.count; i++)
            bind_pattern_default(l, lo->u.path.args.items[i]);
    }
}

/* View the subject of an array pattern as (base pointer, length, element
 * type). Handles arrays, slices and references to either. */
static bool array_pattern_view(Lower *l, Value subject, Wire *base,
                               Wire *len, Type *et) {
    Type st = subject.type;
    int ssid = st.id;
    Wire b = subject.w;
    Wire n = subject.hi != WIRE_NONE ? subject.hi : num(0);
    if (st.kind == RS_TY_PTR && st.id >= 0 &&
        (size_t)st.id < l->mod->ptr_count) {
        const RsPtrDef *pd = &l->mod->ptrs[st.id];
        if (pd->elem_type == RS_TY_SLICE && pd->elem_struct_id >= 0) {
            /* Fat pointers are decomposed values: data in w, length in hi. */
            b = subject.w;
            n = subject.hi != WIRE_NONE ? subject.hi : num(0);
            st.kind = RS_TY_SLICE;
            ssid = pd->elem_struct_id;
        } else if (pd->elem_type == RS_TY_ARRAY) {
            st.kind = RS_TY_ARRAY;
        } else {
            return false;
        }
    }
    if (st.kind == RS_TY_SLICE && ssid >= 0 &&
        (size_t)ssid < l->mod->slice_count) {
        const RsSliceDef *sl = &l->mod->slices[ssid];
        *base = b;
        *len = n;
        *et = type(sl->elem_type, sl->elem_struct_id);
        return true;
    }
    if (st.kind == RS_TY_ARRAY) {
        *base = b;
        *len = num(subject.type.len);
        *et = scalar(subject.type.elem);
        if (subject.type.elem_id >= 0) et->id = subject.type.elem_id;
        return true;
    }
    return false;
}

/* Bind `ref x` pattern variables as pointers to the place the value was
 * fetched from (field address), not as value copies. */
static void bind_pattern_ref_addr(Lower *l, Wire addr, Type ft, const RsExpr *lo) {
    /* Ref bindings to unsized (slice/dyn) places bind the fat pair
     * itself, not a thin pointer to it: callers treat the binding
     * as the slice/dyn value (comparisons, indexing, len). */
    if (ft.kind == RS_TY_SLICE || ft.kind == RS_TY_DYN) {
        bind(l, direct(fetch(l, ft, addr, 0)), false, true,
             lo->u.var.name, lo->u.var.len);
        return;
    }
    /* Preserve array element/length information for `&[T; N]` bindings:
     * a plain pointer intern would lose it and indexing/len would
     * degenerate to an unresolved element type. */
    int pid = ft.kind == RS_TY_ARRAY
                  ? rs_intern_ptr_array(l->mod, ft.elem, ft.elem_id, ft.len,
                                        lo->binding_mut)
                  : rs_intern_ptr(l->mod, ft.kind, ft.id, lo->binding_mut);
    Type pt = type(RS_TY_PTR, pid);
    pt.elem = ft.kind;
    pt.elem_id = ft.id;
    pt.len = ft.len;
    bind(l, direct(value(pt, addr)), false, true,
         lo->u.var.name, lo->u.var.len);
}

/* Match ergonomics: bindings under a `&` pattern bind by reference. */
static int s_pattern_ref_depth = 0;
static bool pattern_binding_is_ref(const RsExpr *lo) {
    return lo && (lo->binding_ref || s_pattern_ref_depth > 0);
}

static void bind_pattern_vars_impl(Lower *l, Value subject, const RsExpr *lo);
static void bind_pattern_vars(Lower *l, Value subject, const RsExpr *lo) {
    bool entered_ref = false;
    if (s_pattern_ref_depth == 0 && subject.type.kind == RS_TY_PTR) {
        s_pattern_ref_depth = 1;
        entered_ref = true;
    }
    bind_pattern_vars_impl(l, subject, lo);
    if (entered_ref) s_pattern_ref_depth = 0;
}

static void bind_pattern_vars_impl(Lower *l, Value subject, const RsExpr *lo) {
    if (!lo) return;
    if (lo->kind == RS_EXPR_TUPLE_LIT && lo->u.tuple_lit.elems.count == 0)
        return;
    if (lo->kind == RS_EXPR_BORROW) {
        /* An explicit `&` pattern resets the binding mode to by-value. */
        int saved_depth = s_pattern_ref_depth;
        s_pattern_ref_depth = 0;
        bind_pattern_vars(l, pattern_deref(l, subject), lo->u.borrow.expr);
        s_pattern_ref_depth = saved_depth;
        return;
    }
    if (lo->kind == RS_EXPR_AT_PATTERN) {
        bind_pattern_value(l, subject,
                           lo->binding_mut || lo->u.at_pattern.is_mut,
                           lo->u.at_pattern.name, lo->u.at_pattern.name_len);
        bind_pattern_vars(l, subject, lo->u.at_pattern.subpat);
        return;
    }
    subject = pattern_subject(l, subject, lo);
    if (lo->kind == RS_EXPR_VAR) {
        if (!pattern_is_const_var(l->mod, lo)) {
            if (pattern_binding_is_ref(lo) && !lo->binding_ref &&
                subject.type.kind == RS_TY_PTR) {
                /* Match ergonomics on an already-reference subject: the
                 * binding is the pointer value itself. */
                bind_pattern_value(l, subject, lo->binding_mut,
                                   lo->u.var.name, lo->u.var.len);
            } else if (pattern_binding_is_ref(lo)) {
                Wire addr2 = subject.w;
                if (!record(l, subject.type)) {
                    addr2 = frame(l, subject.type);
                    put(l, addr2, 0, subject);
                }
                bind_pattern_ref_addr(l, addr2, subject.type, lo);
            } else
                bind_pattern_value(l, subject, lo->binding_mut,
                                   lo->u.var.name, lo->u.var.len);
        }
        return;
    }
    if (lo->kind == RS_EXPR_PATH && subject.type.kind != RS_TY_ENUM) {
        /* Tuple-struct pattern (`Foo(x, y)`, incl. turbofish
         * `Foo::<T>(x, y)`): bind fields from the subject frame. */
        if (lo->u.path.is_call && subject.type.kind == RS_TY_STRUCT &&
            subject.type.id >= 0 &&
            (size_t)subject.type.id < l->mod->struct_count) {
            const RsStructDef *psd = &l->mod->structs[subject.type.id];
            Layout sr = layout(l, subject.type);
            for (size_t ai = 0; ai < lo->u.path.args.count &&
                                ai < psd->field_count; ai++) {
                Type ft = field_type(&psd->fields[ai]);
                const RsExpr *sub = lo->u.path.args.items[ai];
                if (sub->kind == RS_EXPR_VAR && pattern_binding_is_ref(sub) &&
                    !pattern_is_const_var(l->mod, sub)) {
                    bind_pattern_ref_addr(l, offset(subject.w, (int)sr.offsets[ai]),
                                          ft, sub);
                    continue;
                }
                Value fv = fetch(l, ft, subject.w, (int)sr.offsets[ai]);
                bind_pattern_vars(l, fv, sub);
            }
            return;
        }
        bind_pattern_default(l, lo);
        return;
    }
    if (lo->kind == RS_EXPR_PATH && subject.type.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &l->mod->enums[subject.type.id];
        int vid = rs_find_enum_variant(ed, lo->u.path.member, lo->u.path.member_len);
        if (vid < 0) return;
        const RsEnumVariant *ev = &ed->variants[vid];
        if (!ev->has_payload) return;
        if (lo->u.path.is_struct_lit && ev->payload_type == RS_TY_TUPLE &&
            ev->payload_struct_id >= 0 &&
            (size_t)ev->payload_struct_id < l->mod->tuple_count) {
            const RsTupleDef *td3 = &l->mod->tuples[ev->payload_struct_id];
            Layout tr3 = layout(l, type(RS_TY_TUPLE, ev->payload_struct_id));
            Wire pbase3 = offset(subject.w, (int)layout(l, subject.type).offsets[0]);
            for (size_t fi3 = 0; fi3 < lo->u.path.field_count; fi3++) {
                const RsFieldInit *f3 = &lo->u.path.fields[fi3];
                unsigned idx3 = f3->index;
                if (idx3 >= td3->count) continue;
                Type ft3 = tuple_elem_type(td3, idx3);
                if (f3->value->kind == RS_EXPR_VAR && pattern_binding_is_ref(f3->value) &&
                    !pattern_is_const_var(l->mod, f3->value)) {
                    bind_pattern_ref_addr(l, offset(pbase3, (int)tr3.offsets[idx3]),
                                          ft3, f3->value);
                    continue;
                }
                Value fv3 = fetch(l, ft3, pbase3, (int)tr3.offsets[idx3]);
                bind_pattern_vars(l, fv3, f3->value);
            }
            return;
        }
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
                    if (f->value->kind == RS_EXPR_VAR && pattern_binding_is_ref(f->value) &&
                        !pattern_is_const_var(l->mod, f->value)) {
                        bind_pattern_ref_addr(l, offset(pv.w, (int)pr.offsets[fid]),
                                              ft, f->value);
                        continue;
                    }
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[fid]);
                    bind_pattern_vars(l, fv, f->value);
                }
            } else if (lo->u.path.is_call) {
                for (size_t ai = 0; ai < lo->u.path.args.count && ai < psd->field_count; ai++) {
                    Type ft = field_type(&psd->fields[ai]);
                    const RsExpr *sub3 = lo->u.path.args.items[ai];
                    if (sub3->kind == RS_EXPR_VAR && pattern_binding_is_ref(sub3) &&
                        !pattern_is_const_var(l->mod, sub3)) {
                        bind_pattern_ref_addr(l, offset(pv.w, (int)pr.offsets[ai]),
                                              ft, sub3);
                        continue;
                    }
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[ai]);
                    bind_pattern_vars(l, fv, sub3);
                }
            }
        } else if (lo->u.path.is_call && lo->u.path.args.count == 1) {
            Type pt = variant_type(ev);
            if (pt.kind != RS_TY_VOID && !rs_type_is_unresolved(pt.kind) &&
                !(pt.kind == RS_TY_TUPLE && pt.id < 0)) {
                const RsExpr *sub4 = lo->u.path.args.items[0];
                if (sub4->kind == RS_EXPR_VAR && pattern_binding_is_ref(sub4) &&
                    !pattern_is_const_var(l->mod, sub4)) {
                    bind_pattern_ref_addr(l, offset(subject.w,
                                                    (int)layout(l, subject.type).offsets[0]),
                                          pt, sub4);
                } else {
                    Value pv = fetch(l, pt, subject.w,
                                     layout(l, subject.type).offsets[0]);
                    bind_pattern_vars(l, pv, sub4);
                }
            } else {
                bind_pattern_default(l, lo->u.path.args.items[0]);
            }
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
            if (f->value->kind == RS_EXPR_VAR && pattern_binding_is_ref(f->value) &&
                !pattern_is_const_var(l->mod, f->value)) {
                bind_pattern_ref_addr(l, offset(subject.w, (int)sr.offsets[fid]),
                                      ft, f->value);
                continue;
            }
            Value fv = fetch(l, ft, subject.w, (int)sr.offsets[fid]);
            bind_pattern_vars(l, fv, f->value);
        }
    }
    if (lo->kind == RS_EXPR_TUPLE_LIT && subject.type.kind == RS_TY_TUPLE) {
        const RsTupleDef *td = &l->mod->tuples[subject.type.id];
        Layout r = layout(l, subject.type);
        size_t n = lo->u.tuple_lit.elems.count;
        int rest_pos = -1;
        for (size_t i = 0; i < n; i++)
            if (pattern_is_rest_marker(lo->u.tuple_lit.elems.items[i])) rest_pos = (int)i;
        for (size_t i = 0; i < n; i++) {
            const RsExpr *el = lo->u.tuple_lit.elems.items[i];
            if (pattern_is_rest_marker(el)) continue;
            size_t idx;
            if (rest_pos >= 0 && i > (size_t)rest_pos)
                idx = td->count - n + i;
            else
                idx = i;
            if (idx >= td->count) continue;
            Type ft = tuple_elem_type(td, idx);
            if (el->kind == RS_EXPR_VAR && el->binding_ref &&
                !pattern_is_const_var(l->mod, el)) {
                bind_pattern_ref_addr(l, offset(subject.w, (int)r.offsets[idx]),
                                      ft, el);
                continue;
            }
            Value fv = fetch(l, ft, subject.w, r.offsets[idx]);
            bind_pattern_vars(l, fv, el);
        }
    }
    if (lo->kind == RS_EXPR_ARRAY_LIT) {
        Wire base = WIRE_NONE, len = WIRE_NONE;
        Type et;
        if (array_pattern_view(l, subject, &base, &len, &et)) {
            unsigned esz = layout(l, et).size;
            const RsExprList *elems = &lo->u.array_lit.elems;
            size_t n = elems->count;
            int rest_pos = -1;
            for (size_t i = 0; i < n; i++)
                if (pattern_is_rest_marker(elems->items[i])) rest_pos = (int)i;
            for (size_t i = 0; i < n; i++) {
                const RsExpr *el = elems->items[i];
                if (pattern_is_rest_marker(el)) continue;
                Wire idx;
                if (rest_pos >= 0 && i > (size_t)rest_pos)
                    idx = op2(OP_SUB, op2(OP_ADD, len, num((int64_t)i)),
                              num((int64_t)n));
                else
                    idx = num((int64_t)i);
                bind_pattern_vars(l, fetch(l, et, indexed(l, base, et, idx), 0), el);
            }
        }
    }
}

static Wire pattern(Lower *l, Value subject, const RsMatchPat *p) {
    if (p->is_wildcard) return num(1);
    if (subject.type.kind == RS_TY_VOID) return num(1);
    const RsExpr *lo = p->lo;
    if (lo && lo->kind == RS_EXPR_VAR && !pattern_is_const_var(l->mod, lo)) return num(1);
    if (lo && lo->kind == RS_EXPR_TUPLE_LIT && lo->u.tuple_lit.elems.count == 0)
        return num(1);
    if (lo && lo->kind == RS_EXPR_BINARY &&
        lo->u.binary.op == RS_BIN_BITOR)
        return op2(OP_OR, pattern_value(l, subject, lo->u.binary.lhs),
                   pattern_value(l, subject, lo->u.binary.rhs));
    if (lo && lo->kind == RS_EXPR_BORROW)
        return pattern_value(l, subject, lo);
    if (lo && lo->kind == RS_EXPR_AT_PATTERN)
        return pattern_value(l, subject, lo->u.at_pattern.subpat);
    if (lo && lo->kind == RS_EXPR_RANGE)
        return pattern_value(l, subject, lo);
    subject = pattern_subject(l, subject, lo);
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
                    unsigned fid = f->index;
                    if (fid >= psd->field_count) continue;
                    Type ft = field_type(&psd->fields[fid]);
                    if (pattern_arg_is_binding(l, f->value, ft)) continue;
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[fid]);
                    Wire eq = pattern_value(l, fv, f->value);
                    test = op2(OP_AND, test, eq);
                }
            } else if (lo->u.path.is_call) {
                for (size_t i = 0; i < lo->u.path.args.count && i < psd->field_count; i++) {
                    const RsExpr *el = lo->u.path.args.items[i];
                    Type ft = field_type(&psd->fields[i]);
                    if (pattern_arg_is_binding(l, el, ft)) continue;
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[i]);
                    Wire eq = pattern_value(l, fv, el);
                    test = op2(OP_AND, test, eq);
                }
            }
        } else if (lo->u.path.is_call && lo->u.path.args.count == 1 &&
                   !pattern_arg_is_binding(l, lo->u.path.args.items[0], variant_type(ev))) {
            Type pt = variant_type(ev);
            if (pt.kind != RS_TY_VOID && !rs_type_is_unresolved(pt.kind) &&
                !(pt.kind == RS_TY_TUPLE && pt.id < 0)) {
                Value pv = fetch(l, pt, subject.w,
                                 layout(l, subject.type).offsets[0]);
                Wire cond = pattern_value(l, pv, lo->u.path.args.items[0]);
                test = op2(OP_AND, test, cond);            }
        }
        return test;
    }
    if (lo->kind == RS_EXPR_STRUCT_LIT && subject.type.kind == RS_TY_STRUCT) {
        Layout sr = layout(l, subject.type);
        const RsStructDef *psd = &l->mod->structs[subject.type.id];
        Wire test = num(1);
        for (size_t i = 0; i < lo->u.struct_lit.field_count; i++) {
            const RsFieldInit *f = &lo->u.struct_lit.fields[i];
            unsigned fid = f->index;
            if (fid >= psd->field_count) continue;
            Type ft = field_type(&psd->fields[fid]);
            if (pattern_arg_is_binding(l, f->value, ft)) continue;
            Value fv = fetch(l, ft, subject.w, (int)sr.offsets[fid]);
            Wire eq = pattern_value(l, fv, f->value);
            test = op2(OP_AND, test, eq);
        }
        return test;
    }
    if (lo->kind == RS_EXPR_ARRAY_LIT) {
        Wire base = WIRE_NONE, len = WIRE_NONE;
        Type et;
        if (array_pattern_view(l, subject, &base, &len, &et)) {
            const RsExprList *elems = &lo->u.array_lit.elems;
            size_t n = elems->count;
            int rest_pos = -1;
            for (size_t i = 0; i < n; i++)
                if (pattern_is_rest_marker(elems->items[i])) rest_pos = (int)i;
            bool has_rest = rest_pos >= 0;
            size_t fixed = n - (has_rest ? 1 : 0);
            Wire test = cmp(has_rest ? CC_HS : CC_EQ, len, num((int64_t)fixed));
            for (size_t i = 0; i < n; i++) {
                const RsExpr *el = elems->items[i];
                if (pattern_is_rest_marker(el)) continue;
                Wire idx;
                if (has_rest && i > (size_t)rest_pos)
                    idx = op2(OP_SUB, op2(OP_ADD, len, num((int64_t)i)),
                              num((int64_t)n));
                else
                    idx = num((int64_t)i);
                Value v = fetch(l, et, indexed(l, base, et, idx), 0);
                if (!(el->kind == RS_EXPR_VAR && !pattern_is_const_var(l->mod, el))) {
                    Wire eq = pattern_value(l, v, el);
                    test = op2(OP_AND, test, eq);
                }
            }
            return test;
        }
    }
    if (lo->kind == RS_EXPR_TUPLE_LIT && subject.type.kind == RS_TY_TUPLE) {
        const RsTupleDef *td = &l->mod->tuples[subject.type.id];
        Layout r = layout(l, subject.type);
        size_t n = lo->u.tuple_lit.elems.count;
        int rest_pos = -1;
        for (size_t i = 0; i < n; i++)
            if (pattern_is_rest_marker(lo->u.tuple_lit.elems.items[i])) rest_pos = (int)i;
        bool has_rest = rest_pos >= 0;
        size_t fixed = n - (has_rest ? 1 : 0);
        if ((!has_rest && td->count != fixed) ||
            (has_rest && td->count < fixed))
            cf_micro_diag_error_at(lo->span.line, lo->span.col, "tuple pattern length mismatch");
        Wire test = num(1);
        for (size_t i = 0; i < n; i++) {
            const RsExpr *el = lo->u.tuple_lit.elems.items[i];
            if (pattern_is_rest_marker(el)) continue;
            size_t idx = (has_rest && i > (size_t)rest_pos)
                             ? td->count - n + i : i;
            if (idx >= td->count) continue;
            Type t = tuple_elem_type(td, idx);
            Value v = fetch(l, t, subject.w, r.offsets[idx]);
            if (!(el->kind == RS_EXPR_VAR && !pattern_is_const_var(l->mod, el))) {
                Wire eq = pattern_value(l, v, el);
                test = op2(OP_AND, test, eq);
            }
        }
        return test;
    }
    if (lo->kind == RS_EXPR_STR || lo->kind == RS_EXPR_BSTR) {
        Value lit = expression(l, lo);
        return slice_value_eq_literal(l, subject, lit);
    }
    if (lo->kind == RS_EXPR_PATH && lo->u.path.is_call)
        return num(1);
    if (lo->kind == RS_EXPR_VAR && pattern_is_const_var(l->mod, lo) &&
        subject.type.kind == RS_TY_ENUM && subject.type.id >= 0 &&
        (size_t)subject.type.id < l->mod->enum_count) {
        /* Const enum subpattern (e.g. `Some(NONE)`): comparing against
         * the materialized const value mistypes the payload when the
         * const's enum instance differs from the subject's. Compare
         * structurally through the const initializer instead. */
        int ci9 = rs_find_const(l->mod, lo->u.var.name, lo->u.var.len);
        const RsExpr *init9 = ci9 >= 0 ? l->mod->consts[ci9].value : NULL;
        while (init9 && init9->kind == RS_EXPR_BORROW)
            init9 = init9->u.borrow.expr;
        if (init9 && init9->kind == RS_EXPR_PATH && init9->u.path.member) {
            const RsEnumDef *ed9 = &l->mod->enums[subject.type.id];
            int vid9 = rs_find_enum_variant(ed9, init9->u.path.member,
                                            init9->u.path.member_len);
            if (vid9 >= 0) {
                Wire test9 = cmp(CC_EQ, tag(l, subject), num(vid9));
                const RsEnumVariant *ev9 = &ed9->variants[vid9];
                if (ev9->has_payload && init9->u.path.is_call &&
                    init9->u.path.args.count == 1) {
                    Type pt9 = variant_type(ev9);
                    if (pt9.kind != RS_TY_VOID &&
                        !rs_type_is_unresolved(pt9.kind)) {
                        Value pv9 = fetch(l, pt9, subject.w,
                                          layout(l, subject.type).offsets[0]);
                        Wire cond9 = pattern_value(
                            l, pv9, init9->u.path.args.items[0]);
                        test9 = op2(OP_AND, test9, cond9);
                    }
                }
                return test9;
            }
        }
    }
    if (lo->kind == RS_EXPR_VAR && pattern_is_const_var(l->mod, lo)) {
        /* Const patterns compare structurally through the const
         * initializer: materializing the const value can mistype it
         * (UNKNOWN) when its type instance differs from the subject's. */
        int ci8 = rs_find_const(l->mod, lo->u.var.name, lo->u.var.len);
        const RsExpr *init8 = ci8 >= 0 ? l->mod->consts[ci8].value : NULL;
        while (init8 && init8->kind == RS_EXPR_BORROW)
            init8 = init8->u.borrow.expr;
        if (init8 && init8 != lo) return pattern_value(l, subject, init8);
    }
    Value lower = expression(l, lo);
    if (!p->is_range) return binary(l, RS_BIN_EQ, subject, lower).w;
    Wire ge = binary(l, RS_BIN_GE, subject, lower).w;
    if (!p->hi) return ge;
    Wire hb = binary(l, p->range_inclusive ? RS_BIN_LE : RS_BIN_LT,
                     subject, expression(l, p->hi)).w;
    return op2(OP_AND, ge, hb);
}

/* Bind one matched alternative's pattern (or-pattern dispatch calls
 * this only for the alternative whose test succeeded). */
/* Or-pattern canonical bindings: collect every distinct binding
 * name across the arm's alternatives in first-appearance order
 * (the order the checker assigns binding indices), with the type
 * recorded on the pattern variable. */
typedef struct {
    const char *name;
    size_t len;
    Type type;
} OrBind;

static void or_bind_add(OrBind *tab, unsigned *n, unsigned cap,
                        const char *name, size_t len, Type ty) {
    if (!name || (len == 1 && name[0] == '_')) return;
    for (unsigned i = 0; i < *n; i++) {
        if (rs_slice_eq(tab[i].name, tab[i].len, name, len)) {
            if (rs_type_is_unresolved(tab[i].type.kind) &&
                !rs_type_is_unresolved(ty.kind))
                tab[i].type = ty;
            return;
        }
    }
    if (*n < cap) {
        tab[*n].name = name;
        tab[*n].len = len;
        tab[*n].type = ty;
        (*n)++;
    }
}

/* Subject-typed variant of or_collect_expr: binding types come
 * from walking the subject type alongside the pattern (the same
 * types bind_pattern_vars_impl would fetch), not from the pattern
 * variable nodes, whose types are often unresolved. */
static Type or_ref_ptr_type(Lower *l, Type ft, bool mut) {
    int pid = ft.kind == RS_TY_ARRAY
        ? rs_intern_ptr_array(l->mod, ft.elem, ft.elem_id, ft.len, mut)
        : rs_intern_ptr(l->mod, ft.kind, ft.id, mut);
    Type pt = type(RS_TY_PTR, pid);
    pt.elem = ft.kind;
    pt.elem_id = ft.id;
    pt.len = ft.len;
    return pt;
}

static void or_collect_typed(Lower *l, Type subj, const RsExpr *lo,
                             OrBind *tab, unsigned *n, unsigned cap) {
    if (!lo) return;
    switch (lo->kind) {
    case RS_EXPR_VAR: {
        if (pattern_is_const_var(l->mod, lo)) return;
        Type ty = subj;
        if (lo->binding_ref ||
            (pattern_binding_is_ref(lo) && subj.kind != RS_TY_PTR))
            ty = or_ref_ptr_type(l, subj, lo->binding_mut);
        if (rs_type_is_unresolved(ty.kind)) ty = expr_type(lo);
        or_bind_add(tab, n, cap, lo->u.var.name, lo->u.var.len, ty);
        return;
    }
    case RS_EXPR_BORROW: {
        Type inner = subj;
        if (subj.kind == RS_TY_PTR && subj.id >= 0 &&
            (size_t)subj.id < l->mod->ptr_count &&
            !l->mod->ptrs[subj.id].is_fn) {
            const RsPtrDef *pd = &l->mod->ptrs[subj.id];
            inner = type(pd->elem_type, pd->elem_struct_id);
            inner.elem = pd->elem_type;
            inner.elem_id = pd->elem_struct_id;
            inner.len = pd->arr_len ? pd->arr_len : subj.len;
        }
        or_collect_typed(l, inner, lo->u.borrow.expr, tab, n, cap);
        return;
    }
    case RS_EXPR_AT_PATTERN:
        or_bind_add(tab, n, cap, lo->u.at_pattern.name,
                    lo->u.at_pattern.name_len, subj);
        or_collect_typed(l, subj, lo->u.at_pattern.subpat, tab, n, cap);
        return;
    case RS_EXPR_TUPLE_LIT:
        if (subj.kind == RS_TY_TUPLE && subj.id >= 0 &&
            (size_t)subj.id < l->mod->tuple_count) {
            const RsTupleDef *td = &l->mod->tuples[subj.id];
            for (size_t i = 0; i < td->count && i < lo->u.tuple_lit.elems.count; i++)
                or_collect_typed(l, tuple_elem_type(td, (unsigned)i),
                                 lo->u.tuple_lit.elems.items[i], tab, n, cap);
        } else {
            for (size_t i = 0; i < lo->u.tuple_lit.elems.count; i++)
                or_collect_typed(l, expr_type(lo->u.tuple_lit.elems.items[i]),
                                 lo->u.tuple_lit.elems.items[i], tab, n, cap);
        }
        return;
    case RS_EXPR_ARRAY_LIT: {
        Type et = subj.kind == RS_TY_ARRAY ? element(l, subj)
                  : subj.kind == RS_TY_SLICE && subj.id >= 0 &&
                    (size_t)subj.id < l->mod->slice_count
                      ? type(l->mod->slices[subj.id].elem_type,
                             l->mod->slices[subj.id].elem_struct_id)
                      : expr_type(lo);
        for (size_t i = 0; i < lo->u.array_lit.elems.count; i++)
            or_collect_typed(l, et, lo->u.array_lit.elems.items[i], tab, n, cap);
        return;
    }
    case RS_EXPR_STRUCT_LIT:
        if (subj.kind == RS_TY_STRUCT && subj.id >= 0 &&
            (size_t)subj.id < l->mod->struct_count) {
            const RsStructDef *sd = &l->mod->structs[subj.id];
            for (size_t i = 0; i < lo->u.struct_lit.field_count; i++) {
                unsigned fid = lo->u.struct_lit.fields[i].index;
                if (fid >= sd->field_count) continue;
                or_collect_typed(l, field_type(&sd->fields[fid]),
                                 lo->u.struct_lit.fields[i].value, tab, n, cap);
            }
        }
        return;
    case RS_EXPR_PATH:
        if (subj.kind == RS_TY_ENUM && subj.id >= 0 &&
            (size_t)subj.id < l->mod->enum_count &&
            lo->u.path.member) {
            const RsEnumDef *ed = &l->mod->enums[subj.id];
            int vid = rs_find_enum_variant(ed, lo->u.path.member,
                                           lo->u.path.member_len);
            if (vid < 0 || !ed->variants[vid].has_payload) return;
            const RsEnumVariant *ev = &ed->variants[vid];
            Type pt = variant_type(ev);
            if (ev->payload_type == RS_TY_STRUCT && pt.id >= 0 &&
                (size_t)pt.id < l->mod->struct_count &&
                (ev->is_struct_variant || ev->field_count > 1)) {
                const RsStructDef *psd = &l->mod->structs[pt.id];
                if (lo->u.path.is_struct_lit) {
                    for (size_t i = 0; i < lo->u.path.field_count; i++) {
                        unsigned fid = lo->u.path.fields[i].index;
                        if (fid >= psd->field_count) continue;
                        or_collect_typed(l, field_type(&psd->fields[fid]),
                                         lo->u.path.fields[i].value, tab, n, cap);
                    }
                } else if (lo->u.path.is_call) {
                    for (size_t i = 0; i < lo->u.path.args.count && i < psd->field_count; i++)
                        or_collect_typed(l, field_type(&psd->fields[i]),
                                         lo->u.path.args.items[i], tab, n, cap);
                }
            } else if (ev->payload_type == RS_TY_TUPLE && pt.id >= 0 &&
                       (size_t)pt.id < l->mod->tuple_count) {
                const RsTupleDef *td = &l->mod->tuples[pt.id];
                if (lo->u.path.is_struct_lit) {
                    for (size_t i = 0; i < lo->u.path.field_count; i++) {
                        unsigned idx3 = lo->u.path.fields[i].index;
                        if (idx3 >= td->count) continue;
                        or_collect_typed(l, tuple_elem_type(td, idx3),
                                         lo->u.path.fields[i].value, tab, n, cap);
                    }
                } else if (lo->u.path.is_call) {
                    for (size_t i = 0; i < lo->u.path.args.count && i < td->count; i++)
                        or_collect_typed(l, tuple_elem_type(td, (unsigned)i),
                                         lo->u.path.args.items[i], tab, n, cap);
                }
            } else if (lo->u.path.is_call && lo->u.path.args.count == 1) {
                or_collect_typed(l, pt, lo->u.path.args.items[0], tab, n, cap);
            }
            return;
        }
        if (subj.kind == RS_TY_STRUCT && subj.id >= 0 &&
            (size_t)subj.id < l->mod->struct_count && lo->u.path.is_call) {
            const RsStructDef *sd = &l->mod->structs[subj.id];
            for (size_t i = 0; i < lo->u.path.args.count && i < sd->field_count; i++)
                or_collect_typed(l, field_type(&sd->fields[i]),
                                 lo->u.path.args.items[i], tab, n, cap);
        }
        return;
    default:
        return;
    }
}

static void or_collect_pat(Lower *l, Value subject, const RsMatchPat *p,
                           OrBind *tab, unsigned *n, unsigned cap) {
    if (p->bind_name) {
        /* Type from the variant payload, mirroring
         * match_bind_one_pattern's bind_ref handling. */
        Type ty = scalar(RS_TY_I64);
        const RsExpr *lo2 = p->lo;
        Value subj2 = subject;
        while (lo2 && lo2->kind == RS_EXPR_BORROW) {
            subj2 = pattern_deref(l, subj2);
            lo2 = lo2->u.borrow.expr;
        }
        if (subj2.type.kind == RS_TY_ENUM && lo2 &&
            lo2->kind == RS_EXPR_PATH && subj2.type.id >= 0 &&
            (size_t)subj2.type.id < l->mod->enum_count) {
            const RsEnumDef *ed = &l->mod->enums[subj2.type.id];
            int vid = rs_find_enum_variant(ed, lo2->u.path.member,
                                           lo2->u.path.member_len);
            if (vid >= 0 && ed->variants[vid].has_payload) {
                ty = variant_type(&ed->variants[vid]);
                if (p->bind_ref && !rs_type_is_unresolved(ty.kind)) {
                    int pid = rs_intern_ptr(l->mod, ty.kind, ty.id,
                                            p->bind_mut);
                    ty = type(RS_TY_PTR, pid);
                }
            }
        }
        or_bind_add(tab, n, cap, p->bind_name, p->bind_len, ty);
        return;
    }
    or_collect_typed(l, subject.type, p->lo, tab, n, cap);
}

static void match_bind_one_pattern(Lower *l, Value subject,
                                   const RsMatchPat *p, bool subject_ref) {
    const RsExpr *lo = p->lo;
    if (!lo) return;
    if (p->bind_name) {
        const RsExpr *lo2 = lo;
        Value subj2 = subject;
        while (lo2 && lo2->kind == RS_EXPR_BORROW) {
            subj2 = pattern_deref(l, subj2);
            lo2 = lo2->u.borrow.expr;
        }
        if (subj2.type.kind != RS_TY_ENUM || !lo2 ||
            lo2->kind != RS_EXPR_PATH) {
            bind_pattern_default(l, lo);
            return;
        }
        const RsEnumDef *ed = &l->mod->enums[subj2.type.id];
        int vid = rs_find_enum_variant(ed, lo2->u.path.member, lo2->u.path.member_len);
        if (vid < 0 || !ed->variants[vid].has_payload) {
            bind_pattern_default(l, lo);
            return;
        }
        Value pv = payload(l, subj2, vid);
        if (p->bind_ref) {
            Wire paddr = record(l, pv.type)
                             ? pv.w
                             : offset(subj2.w, (int)layout(l, subj2.type).offsets[0]);
            int pid = rs_intern_ptr(l->mod, pv.type.kind, pv.type.id,
                                    p->bind_mut);
            bind(l, direct(value(type(RS_TY_PTR, pid), paddr)),
                 false, true, p->bind_name, p->bind_len);
        } else {
            bind_pattern_value(l, pv, p->bind_mut,
                               p->bind_name, p->bind_len);
        }
        return;
    }
    if (subject_ref && s_pattern_ref_depth == 0) {
        s_pattern_ref_depth = 1;
        bind_pattern_vars(l, subject, lo);
        s_pattern_ref_depth = 0;
    } else {
        bind_pattern_vars(l, subject, lo);
    }
    if (p->has_rest && p->rest_name && lo->kind == RS_EXPR_ARRAY_LIT) {
        Wire base = WIRE_NONE, len = WIRE_NONE;
        Type et;
        if (array_pattern_view(l, subject, &base, &len, &et)) {
            size_t n = lo->u.array_lit.elems.count;
            size_t fixed = 0;
            for (size_t si = 0; si < n; si++)
                if (!pattern_is_rest_marker(lo->u.array_lit.elems.items[si]))
                    fixed++;
            size_t start = p->rest_pos >= 0 ? (size_t)p->rest_pos : fixed;
            if (start > fixed) start = fixed;
            Value tail = {type(RS_TY_SLICE, p->rest_type),
                          indexed(l, base, et, num((int64_t)start)),
                          op2(OP_SUB, len, num((int64_t)fixed))};
            bind(l, direct(tail), false, true, p->rest_name, p->rest_len);
        }
    }
}

static Value match_expr(Lower *l, const RsExpr *e, Type t) {
    Value subject = expression(l, e->u.match_expr.subject);
    if (subject.type.kind == RS_TY_UNKNOWN || subject.type.kind == RS_TY_INFER) {
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
        return default_value(l, t);
    }
    Binding result = temporary(l, t);
    unsigned end = label();
    for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
        const RsMatchArm *arm = &e->u.match_expr.arms[i];
        unsigned saved = l->count, next = label();
        Wire test = WIRE_NONE;
        bool wildcard = false;
        bool slice = subject.type.kind == RS_TY_SLICE || subject.type.kind == RS_TY_ARRAY;
        Wire conds[16];
        for (size_t j = 0; j < arm->pat_count; j++) {
            const RsMatchPat *pat = &arm->pats[j];
            Wire cond;
            if (slice && pat->lo && pat->lo->kind == RS_EXPR_ARRAY_LIT) {
                /* Test length before loading any elements (trailing `..`
                 * allows a longer subject; exact otherwise). */
                Wire length = subject.type.kind == RS_TY_SLICE
                              ? subject.hi : num(subject.type.len);
                const RsExprList *selems = &pat->lo->u.array_lit.elems;
                size_t sn = selems->count;
                bool shas_rest = false;
                for (size_t si = 0; si < sn; si++)
                    if (pattern_is_rest_marker(selems->items[si]))
                        shas_rest = true;
                Wire enough = cmp(shas_rest ? CC_HS : CC_EQ, length,
                                  num((int64_t)(sn - (shas_rest ? 1 : 0))));
                Wire cell = frame(l, scalar(RS_TY_BOOL));
                put(l, cell, 0, value(scalar(RS_TY_BOOL), num(0)));
                unsigned skip = label();
                branch(OP_BRZ, enough, skip);
                put(l, cell, 0, value(scalar(RS_TY_BOOL), pattern(l, subject, pat)));
                mark(skip);
                cond = fetch(l, scalar(RS_TY_BOOL), cell, 0).w;
            } else {
                cond = pattern(l, subject, pat);
            }
            if (j < 16) conds[j] = cond;
            test = j ? op2(OP_OR, test, cond) : cond;
            wildcard |= pat->is_wildcard;
        }
        if (!wildcard) branch(OP_BRZ, test, next);
        {
            unsigned bind_done = label();
            if (arm->pat_count > 1) {
                /* Pre-bind canonical memory-backed slots for every
                 * distinct name (first-alternative order = checker
                 * binding indices), zero them, then let the taken
                 * alternative write through bind()'s reuse window.
                 * Flop slots would not join across the alt branches;
                 * frame stores do. */
                OrBind tab9[64];
                unsigned tn9 = 0;
                for (size_t j = 0; j < arm->pat_count; j++)
                    or_collect_pat(l, subject, &arm->pats[j], tab9, &tn9, 64);
                s_bind_reuse_base = l->count;
                for (unsigned bi9 = 0; bi9 < tn9; bi9++) {
                    Type ty9 = tab9[bi9].type;
                    if (rs_type_is_unresolved(ty9.kind) ||
                        ty9.kind == RS_TY_VOID)
                        ty9 = scalar(RS_TY_I64);
                    Binding nb9 = temporary(l, ty9);
                    if (record(l, ty9))
                        copy_bytes(nb9.value.w, WIRE_NONE, layout(l, ty9).size);
                    else
                        set(l, nb9, value(ty9, num(0)));
                    bind(l, nb9, false, true, tab9[bi9].name, tab9[bi9].len);
                }
                s_bind_reuse_count = tn9;
            }
            for (size_t j = 0; j < arm->pat_count; j++) {
                if (j + 1 < arm->pat_count && j < 16) {
                    unsigned alt_next = label();
                    branch(OP_BRZ, conds[j], alt_next);


                    match_bind_one_pattern(l, subject, &arm->pats[j],
                                           e->u.match_expr.subject_ref != 0);
                    jump(bind_done);
                    mark(alt_next);
                } else {
                    match_bind_one_pattern(l, subject, &arm->pats[j],
                                           e->u.match_expr.subject_ref != 0);
                }
            }
            s_bind_reuse_count = 0;
            mark(bind_done);        }
        if (arm->guard) branch(OP_BRZ, expression(l, arm->guard).w, next);
        if (e->u.match_expr.subject_ref == 0 &&
            e->u.match_expr.subject->kind == RS_EXPR_VAR) {
            /* By-value pattern bindings snapshot (and now own) pieces
             * of the subject: the subject local must not drop them
             * again at scope end. Clear its live flag once this arm
             * is taken and owns snapshots. */
            bool any_owned9 = false;
            for (unsigned bi9 = saved; bi9 < l->count; bi9++)
                if (l->locals[bi9].drop >= 0 &&
                    l->locals[bi9].live != WIRE_NONE)
                    any_owned9 = true;
            if (any_owned9) {
                const RsExpr *se9 = e->u.match_expr.subject;
                int sidx9 = -1;
                if (se9->binding != (unsigned)-1 &&
                    se9->binding < l->count &&
                    rs_slice_eq(l->local_names[se9->binding], l->local_name_lens[se9->binding], se9->u.var.name, se9->u.var.len))
                    sidx9 = (int)se9->binding;
                else
                    sidx9 = find_local_binding(l, se9->u.var.name,
                                               se9->u.var.len);
                if (sidx9 >= 0 && (unsigned)sidx9 < saved)
                    live_clear_binding(l, l->locals[sidx9]);
            }
        }
        if (arm->body->type == RS_TY_VOID && t.kind != RS_TY_VOID)
            (void)expression(l, arm->body);
        else if (e->u.match_expr.arm_count == 2 && i == 1 && wildcard && !arm->guard &&
                 arm->body->kind == RS_EXPR_DEFAULT &&
                 arm->body->type == RS_TY_INFER)
            set(l, result, zero_value(l, t)); /* unreachable destructuring miss arm */
        else if (e->u.match_expr.arm_count == 2 && i == 1 && wildcard && !arm->guard &&
                 arm->body->kind == RS_EXPR_INT && arm->body->u.int_lit.val == 0 &&
                 (record(l, t) || t.kind == RS_TY_SLICE))
            (void)0; /* unreachable fallback arm from if-let / while-let extraction */
        else
            set(l, result, typed_expr(l, arm->body, t));
        cleanup(l, saved);
        l->count = saved;
        jump(end);
        mark(next);
        if (wildcard && !arm->guard) break;
    }
    mark(end);
    return get(l, result);
}

/* Lower a boolean condition directly into one or more conditional branches.
 * Short-circuit && / || chains do not need a materialized 0/1 result when the
 * condition only feeds control flow; branching on each operand avoids the
 * extra live-flag/temp slot and duplicate comparison materialization. */
static void emit_cond_branch(Lower *l, const RsExpr *cond, unsigned target,
                             bool when_true) {
    if (cond && cond->kind == RS_EXPR_BINARY &&
        (cond->u.binary.op == RS_BIN_AND || cond->u.binary.op == RS_BIN_OR)) {
        bool is_and = cond->u.binary.op == RS_BIN_AND;
        if (is_and && !when_true) {
            /* false && ... -> false: both sides must pass. */
            emit_cond_branch(l, cond->u.binary.lhs, target, false);
            emit_cond_branch(l, cond->u.binary.rhs, target, false);
        } else if (is_and && when_true) {
            unsigned done = label();
            emit_cond_branch(l, cond->u.binary.lhs, done, false);
            emit_cond_branch(l, cond->u.binary.rhs, target, true);
            mark(done);
        } else if (!is_and && when_true) {
            /* true || ... -> true: either side suffices. */
            emit_cond_branch(l, cond->u.binary.lhs, target, true);
            emit_cond_branch(l, cond->u.binary.rhs, target, true);
        } else {
            unsigned done = label();
            emit_cond_branch(l, cond->u.binary.lhs, done, true);
            emit_cond_branch(l, cond->u.binary.rhs, target, false);
            mark(done);
        }
        return;
    }
    Wire w = expression(l, cond).w;
    branch(when_true ? OP_BRNZ : OP_BRZ, w, target);
}

static Value conditional(Lower *l, const RsExpr *e, Type t) {
    if (e->label && e->label_len) {
        Binding result = temporary(l, t);
        unsigned base = l->count;

        unsigned end = label();
        Loop loop;
        memset(&loop, 0, sizeof(loop));
        loop.parent = l->loop;
        loop.label = e->label;
        loop.label_len = e->label_len;
        loop.base = base;
        loop.end = end;
        loop.result = result;
        loop.has_result = true;
        loop.result_type = t;
        l->loop = &loop;
        Value v = block(l, &e->u.if_expr.then_blk, t);
        set(l, result, v);
        jump(end);
        mark(end);
        l->loop = loop.parent;
        return get(l, result);
    }
    if (e->u.if_expr.cond->kind == RS_EXPR_BOOL && e->u.if_expr.cond->u.bool_val) {
        if (!e->u.if_expr.has_else && !e->u.if_expr.then_blk.count &&
            !e->u.if_expr.then_blk.tail)
            return t.kind == RS_TY_VOID ? unit() : default_value(l, t);
        return block(l, &e->u.if_expr.then_blk, t);
    }
    Binding result = temporary(l, t);
    unsigned otherwise = label(), end = label();
    emit_cond_branch(l, e->u.if_expr.cond, otherwise, false);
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
    return get(l, result);
}

static bool lower_is_simd_intrinsic(const char *n, size_t nl) {
    static const char *const names[] = {
        "vdupq_n_u8", "vld1q_u8", "vreinterpretq_u16_u8", "vshrn_n_u16",
        "vreinterpret_u64_u8", "vget_lane_u64", "vrev16q_u8", "vceqq_u8",
        "vandq_u8", "vorrq_u8", "vpmaxq_u8", "vreinterpretq_u64_u8",
        "vgetq_lane_u64", "vshrq_n_u8", "vextq_u8", "vqtbl1q_u8",
        "_mm_set1_epi8", "_mm_load_si128", "_mm_loadu_si128",
        "_mm_cmpeq_epi8", "_mm_movemask_epi8", "_mm_and_si128",
        "_mm_or_si128", "_mm_srli_epi16", "_mm_alignr_epi8",
        "_mm_shuffle_epi8", "_mm_extract_epi8", "_mm_extract_epi64",
        "_mm256_set1_epi8", "_mm256_load_si256", "_mm256_loadu_si256",
        "_mm256_cmpeq_epi8", "_mm256_movemask_epi8", "_mm256_and_si256",
        "_mm256_or_si256", "_mm256_srli_epi16", "_mm256_alignr_epi8",
        "_mm256_shuffle_epi8", "_mm256_permute2x128_si256",
        "_mm256_permute4x64_epi64", "_mm256_broadcastsi128_si256",
        "_mm256_unpacklo_epi8", "_mm256_unpackhi_epi8",
        "_mm256_extract_epi64", "_mm256_extract_epi8",
        "_mm_setr_epi8", "_mm256_setr_epi8",
        "_mm_setzero_si128", "_mm256_setzero_si256",
        "_mm_xor_si128", "_mm256_xor_si256",
        "_mm_subs_epu8", "_mm256_subs_epu8",
        "_mm_cmpgt_epi8", "_mm256_cmpgt_epi8",
        "_mm_testz_si128", "_mm256_testz_si256",
        "_mm_prefetch",
        "_mm_cmpgt_epi8", "_mm_mulhi_epu16", "_mm_mullo_epi16",
        "_mm_sub_epi16", "_mm_add_epi64", "_mm_mul_epu32",
        "_mm_mullo_epi32", "_mm_slli_epi16", "_mm_slli_epi32",
        "_mm_srli_epi32", "_mm_srli_epi64", "_mm_shuffle_epi32",
        "_mm_cvtsi128_si64", "_mm_insert_epi64", "_mm_storeu_si128",
        "_mm_set_epi64x", "_mm_set_epi32", "_mm_set_epi16", "_mm_set_epi8",
        "_mm_set1_epi64x", "_mm_set1_epi32", "_mm_set1_epi16"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strlen(names[i]) == nl && memcmp(names[i], n, nl) == 0) return true;
    return false;
}

static Value lower_simd_intrinsic(Lower *l, const RsExpr *e) {
    const char *n = e->u.call.name;
    size_t nl = e->u.call.name_len;
    Type rt = expr_type(e);
    unsigned sz = layout(l, rt).size;
    const RsExprList *args = &e->u.call.args;
    if (RS_STR_EQ(n, nl, "vdupq_n_u8")) {
        Value b = convert(l, scalar(RS_TY_U8), expression(l, args->items[0]));
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++)
            store(scalar(RS_TY_U8), offset(dest, i), 0, b.w);
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "vld1q_u8")) {
        Wire ptr = expression(l, args->items[0]).w;
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++)
            store(scalar(RS_TY_U8), offset(dest, i), 0,
                  load(scalar(RS_TY_U8), op2(OP_ADD, ptr, num(i)), 0));
        return value(rt, dest);
    }
    if ((RS_STR_EQ(n, nl, "vreinterpretq_u16_u8")) ||
        (RS_STR_EQ(n, nl, "vreinterpret_u64_u8")) ||
        (RS_STR_EQ(n, nl, "vreinterpretq_u64_u8"))) {
        Value a = expression(l, args->items[0]);
        Wire dest = frame(l, rt);
        copy_bytes(dest, a.w, sz);
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "vrev16q_u8")) {
        Value a = expression(l, args->items[0]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++)
            store(scalar(RS_TY_U8), offset(dest, i), 0,
                  load(scalar(RS_TY_U8), offset(a.w, i ^ 1), 0));
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "vceqq_u8")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++) {
            Wire av = load(scalar(RS_TY_U8), offset(a.w, i), 0);
            Wire bv = load(scalar(RS_TY_U8), offset(b.w, i), 0);
            Wire eq = mux(cmp(CC_EQ, av, bv), num(255), num(0));
            store(scalar(RS_TY_U8), offset(dest, i), 0, eq);
        }
        return value(rt, dest);
    }
    if ((RS_STR_EQ(n, nl, "vandq_u8")) ||
        (RS_STR_EQ(n, nl, "vorrq_u8"))) {
        bool is_and = memcmp(n, "vandq_u8", 8) == 0;
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++) {
            Wire av = load(scalar(RS_TY_U8), offset(a.w, i), 0);
            Wire bv = load(scalar(RS_TY_U8), offset(b.w, i), 0);
            store(scalar(RS_TY_U8), offset(dest, i), 0,
                  op2(is_and ? OP_AND : OP_OR, av, bv));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "vpmaxq_u8")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned half = 0; half < 2; half++) {
            Wire src = half ? b.w : a.w;
            for (unsigned i = 0; i < 8 && 2 * i + 1 < sz; i++) {
                Wire x = load(scalar(RS_TY_U8), offset(src, 2 * i), 0);
                Wire y = load(scalar(RS_TY_U8), offset(src, 2 * i + 1), 0);
                Wire mx = mux(cmp(CC_GT, x, y), x, y);
                store(scalar(RS_TY_U8), offset(dest, half * 8 + i), 0, mx);
            }
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "vshrn_n_u16")) {
        Value a = expression(l, args->items[0]);
        Wire sh = expression(l, args->items[1]).w;
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < 8; i++) {
            Wire v16 = load(scalar(RS_TY_U16), offset(a.w, 2 * i), 0);
            Wire v32 = convert(l, scalar(RS_TY_U32),
                               value(scalar(RS_TY_U16), v16)).w;
            Wire r = op2(OP_LSR, v32, sh);
            store(scalar(RS_TY_U8), offset(dest, i), 0, r);
        }
        return value(rt, dest);
    }
    if ((RS_STR_EQ(n, nl, "vget_lane_u64")) ||
        (RS_STR_EQ(n, nl, "vgetq_lane_u64"))) {
        Value a = expression(l, args->items[0]);
        Wire lane = expression(l, args->items[1]).w;
        Wire addr = op2(OP_ADD, a.w, op2(OP_MUL, lane, num(8)));
        return value(scalar(RS_TY_U64), load(scalar(RS_TY_U64), addr, 0));
    }
    if (RS_STR_EQ(n, nl, "vshrq_n_u8")) {
        Value a = expression(l, args->items[0]);
        Wire sh = expression(l, args->items[1]).w;
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++) {
            Wire v = load(scalar(RS_TY_U8), offset(a.w, i), 0);
            store(scalar(RS_TY_U8), offset(dest, i), 0,
                  op2(OP_LSR, v, sh));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "vextq_u8")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        const RsExpr *imm = args->items[2];
        Wire dest = frame(l, rt);
        if (imm->kind == RS_EXPR_INT) {
            uint64_t off = imm->u.int_lit.val & 15;
            for (unsigned i = 0; i < sz; i++) {
                uint64_t j = i + off;
                Wire src = j < 16 ? a.w : b.w;
                unsigned si = (unsigned)(j & 15);
                store(scalar(RS_TY_U8), offset(dest, i), 0,
                      load(scalar(RS_TY_U8), offset(src, si), 0));
            }
        } else {
            Wire off = expression(l, args->items[2]).w;
            for (unsigned i = 0; i < sz; i++) {
                Wire j = op2(OP_ADD, off, num(i));
                Wire from_b = cmp(CC_GE, j, num(16));
                Wire idx = op2(OP_AND, j, num(15));
                Wire av = load(scalar(RS_TY_U8),
                               op2(OP_ADD, a.w, idx), 0);
                Wire bv = load(scalar(RS_TY_U8),
                               op2(OP_ADD, b.w, idx), 0);
                store(scalar(RS_TY_U8), offset(dest, i), 0,
                      mux(from_b, bv, av));
            }
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "vqtbl1q_u8")) {
        Value table = expression(l, args->items[0]);
        Value idxv = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++) {
            Wire idx = load(scalar(RS_TY_U8), offset(idxv.w, i), 0);
            Wire safe = op2(OP_AND, idx, num(15));
            Wire val = load(scalar(RS_TY_U8),
                            op2(OP_ADD, table.w, safe), 0);
            store(scalar(RS_TY_U8), offset(dest, i), 0,
                  mux(cmp(CC_LT, idx, num(16)), val, num(0)));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_set1_epi8") ||
        RS_STR_EQ(n, nl, "_mm256_set1_epi8")) {
        Wire b = convert(l, scalar(RS_TY_U8),
                         expression(l, args->items[0])).w;
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++)
            store(scalar(RS_TY_U8), offset(dest, i), 0, b);
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_load_si128") ||
        RS_STR_EQ(n, nl, "_mm_loadu_si128") ||
        RS_STR_EQ(n, nl, "_mm256_load_si256") ||
        RS_STR_EQ(n, nl, "_mm256_loadu_si256")) {
        Wire ptr = expression(l, args->items[0]).w;
        Wire dest = frame(l, rt);
        copy_bytes(dest, ptr, sz);
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_cmpeq_epi8") ||
        RS_STR_EQ(n, nl, "_mm256_cmpeq_epi8")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++) {
            Wire av = load(scalar(RS_TY_U8), offset(a.w, i), 0);
            Wire bv = load(scalar(RS_TY_U8), offset(b.w, i), 0);
            Wire eq = mux(cmp(CC_EQ, av, bv), num(255), num(0));
            store(scalar(RS_TY_U8), offset(dest, i), 0, eq);
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_movemask_epi8") ||
        RS_STR_EQ(n, nl, "_mm256_movemask_epi8")) {
        Value a = expression(l, args->items[0]);
        Wire res = num(0);
        for (unsigned i = 0; i < sz; i++) {
            Wire bv = load(scalar(RS_TY_U8), offset(a.w, i), 0);
            Wire bu = convert(l, scalar(RS_TY_U32),
                              value(scalar(RS_TY_U8), bv)).w;
            Wire bit = shift(OP_LSR_IMM, bu, 7);
            res = op2(OP_OR, res, shift(OP_SHL_IMM, bit, i));
        }
        return value(scalar(RS_TY_I32), res);
    }
    if (RS_STR_EQ(n, nl, "_mm_and_si128") ||
        RS_STR_EQ(n, nl, "_mm_or_si128") ||
        RS_STR_EQ(n, nl, "_mm256_and_si256") ||
        RS_STR_EQ(n, nl, "_mm256_or_si256")) {
        bool is_and = RS_STR_EQ(n, nl, "_mm_and_si128") ||
                      RS_STR_EQ(n, nl, "_mm256_and_si256");
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++) {
            Wire av = load(scalar(RS_TY_U8), offset(a.w, i), 0);
            Wire bv = load(scalar(RS_TY_U8), offset(b.w, i), 0);
            store(scalar(RS_TY_U8), offset(dest, i), 0,
                  op2(is_and ? OP_AND : OP_OR, av, bv));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_srli_epi16") ||
        RS_STR_EQ(n, nl, "_mm256_srli_epi16")) {
        Value a = expression(l, args->items[0]);
        Wire sh = expression(l, args->items[1]).w;
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz / 2; i++) {
            Wire v = load(scalar(RS_TY_U16), offset(a.w, 2 * i), 0);
            Wire w32 = convert(l, scalar(RS_TY_U32),
                               value(scalar(RS_TY_U16), v)).w;
            store(scalar(RS_TY_U16), offset(dest, 2 * i), 0,
                  op2(OP_LSR, w32, sh));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_alignr_epi8") ||
        RS_STR_EQ(n, nl, "_mm256_alignr_epi8")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        const RsExpr *imm = args->items[2];
        Wire dest = frame(l, rt);
        for (unsigned lane = 0; lane < sz / 16; lane++) {
            if (imm->kind == RS_EXPR_INT) {
                unsigned count = (unsigned)imm->u.int_lit.val & 15;
                for (unsigned i = 0; i < 16; i++) {
                    unsigned j = i + count;
                    Wire src = j < 16 ? b.w : a.w;
                    unsigned si = lane * 16 + (j & 15);
                    store(scalar(RS_TY_U8), offset(dest, lane * 16 + i), 0,
                          load(scalar(RS_TY_U8), offset(src, si), 0));
                }
            } else {
                Wire count = expression(l, imm).w;
                for (unsigned i = 0; i < 16; i++) {
                    Wire j = op2(OP_ADD, count, num(i));
                    Wire idx = op2(OP_AND, j, num(15));
                    Wire from_b = cmp(CC_LT, j, num(16));
                    Wire bv = load(scalar(RS_TY_U8),
                                   op2(OP_ADD, b.w,
                                       op2(OP_ADD, idx, num(lane * 16))), 0);
                    Wire av = load(scalar(RS_TY_U8),
                                   op2(OP_ADD, a.w,
                                       op2(OP_ADD, idx, num(lane * 16))), 0);
                    store(scalar(RS_TY_U8), offset(dest, lane * 16 + i), 0,
                          mux(from_b, bv, av));
                }
            }
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_shuffle_epi8") ||
        RS_STR_EQ(n, nl, "_mm256_shuffle_epi8")) {
        Value table = expression(l, args->items[0]);
        Value idxv = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned lane = 0; lane < sz / 16; lane++) {
            for (unsigned i = 0; i < 16; i++) {
                Wire idx = load(scalar(RS_TY_U8),
                                offset(idxv.w, lane * 16 + i), 0);
                Wire safe = op2(OP_AND, idx, num(15));
                Wire val = load(scalar(RS_TY_U8),
                                op2(OP_ADD, table.w,
                                    op2(OP_ADD, safe, num(lane * 16))), 0);
                Wire in_range = cmp(CC_EQ,
                                    op2(OP_AND, idx, num(0x80)), num(0));
                store(scalar(RS_TY_U8), offset(dest, lane * 16 + i), 0,
                      mux(in_range, val, num(0)));
            }
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_extract_epi8") ||
        RS_STR_EQ(n, nl, "_mm256_extract_epi8")) {
        Value a = expression(l, args->items[0]);
        Wire idx = expression(l, args->items[1]).w;
        Wire addr = op2(OP_ADD, a.w, idx);
        Wire bv = load(scalar(RS_TY_U8), addr, 0);
        Wire r32 = convert(l, scalar(RS_TY_I32),
                           value(scalar(RS_TY_U8), bv)).w;
        return value(scalar(RS_TY_I32), r32);
    }
    if (RS_STR_EQ(n, nl, "_mm_setr_epi8") ||
        RS_STR_EQ(n, nl, "_mm256_setr_epi8")) {
        Wire dest = frame(l, rt);
        for (size_t i = 0; i < args->count && i < sz; i++) {
            Wire b = convert(l, scalar(RS_TY_U8),
                             expression(l, args->items[i])).w;
            store(scalar(RS_TY_U8), offset(dest, i), 0, b);
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_setzero_si128") ||
        RS_STR_EQ(n, nl, "_mm256_setzero_si256")) {
        Wire dest = frame(l, rt);
        copy_bytes(dest, WIRE_NONE, sz);
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_xor_si128") ||
        RS_STR_EQ(n, nl, "_mm256_xor_si256")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++) {
            Wire av = load(scalar(RS_TY_U8), offset(a.w, i), 0);
            Wire bv = load(scalar(RS_TY_U8), offset(b.w, i), 0);
            store(scalar(RS_TY_U8), offset(dest, i), 0,
                  op2(OP_XOR, av, bv));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_subs_epu8") ||
        RS_STR_EQ(n, nl, "_mm256_subs_epu8")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++) {
            Wire av = load(scalar(RS_TY_U8), offset(a.w, i), 0);
            Wire bv = load(scalar(RS_TY_U8), offset(b.w, i), 0);
            Wire diff = op2(OP_SUB, av, bv);
            Wire sat = mux(cmp(CC_LO, av, bv), num(0), diff);
            store(scalar(RS_TY_U8), offset(dest, i), 0, sat);
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_cmpgt_epi8") ||
        RS_STR_EQ(n, nl, "_mm256_cmpgt_epi8")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < sz; i++) {
            Wire av = load(scalar(RS_TY_U8), offset(a.w, i), 0);
            Wire bv = load(scalar(RS_TY_U8), offset(b.w, i), 0);
            Wire an = op2(OP_XOR, av, num(0x80));
            Wire bn = op2(OP_XOR, bv, num(0x80));
            store(scalar(RS_TY_U8), offset(dest, i), 0,
                  mux(cmp(CC_HI, an, bn), num(255), num(0)));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_testz_si128") ||
        RS_STR_EQ(n, nl, "_mm256_testz_si256")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire acc = num(0);
        for (unsigned i = 0; i < sz; i++) {
            Wire av = load(scalar(RS_TY_U8), offset(a.w, i), 0);
            Wire bv = load(scalar(RS_TY_U8), offset(b.w, i), 0);
            acc = op2(OP_OR, acc, op2(OP_AND, av, bv));
        }
        return value(scalar(RS_TY_I32),
                     mux(cmp(CC_EQ, acc, num(0)), num(1), num(0)));
    }
    if (RS_STR_EQ(n, nl, "_mm_prefetch") ||
        RS_STR_EQ(n, nl, "_mm_storeu_si128")) {
        if (RS_STR_EQ(n, nl, "_mm_storeu_si128") && args->count == 2) {
            Wire ptr = expression(l, args->items[0]).w;
            Value a = expression(l, args->items[1]);
            copy_bytes(ptr, a.w, 16);
            return unit();
        }
        for (size_t i = 0; i < args->count; i++)
            (void)expression(l, args->items[i]);
        return unit();
    }
    if (RS_STR_EQ(n, nl, "_mm_cmpgt_epi8")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < 16; i++) {
            Wire av = load(scalar(RS_TY_U8), offset(a.w, i), 0);
            Wire bv = load(scalar(RS_TY_U8), offset(b.w, i), 0);
            Wire an = op2(OP_XOR, av, num(0x80));
            Wire bn = op2(OP_XOR, bv, num(0x80));
            store(scalar(RS_TY_U8), offset(dest, i), 0,
                  mux(cmp(CC_HI, an, bn), num(255), num(0)));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_mulhi_epu16") ||
        RS_STR_EQ(n, nl, "_mm_mullo_epi16")) {
        bool hi = RS_STR_EQ(n, nl, "_mm_mulhi_epu16");
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < 8; i++) {
            Wire av = load(scalar(RS_TY_U16), offset(a.w, i * 2), 0);
            Wire bv = load(scalar(RS_TY_U16), offset(b.w, i * 2), 0);
            Wire au = convert(l, scalar(RS_TY_U32),
                              value(scalar(RS_TY_U16), av)).w;
            Wire bu = convert(l, scalar(RS_TY_U32),
                              value(scalar(RS_TY_U16), bv)).w;
            Wire p = op2(OP_MUL, au, bu);
            if (hi) p = shift(OP_LSR_IMM, p, 16);
            store(scalar(RS_TY_U16), offset(dest, i * 2), 0, p);
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_sub_epi16")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < 8; i++) {
            Wire av = load(scalar(RS_TY_U16), offset(a.w, i * 2), 0);
            Wire bv = load(scalar(RS_TY_U16), offset(b.w, i * 2), 0);
            store(scalar(RS_TY_U16), offset(dest, i * 2), 0,
                  op2(OP_SUB, av, bv));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_add_epi64")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < 2; i++) {
            Wire av = load(scalar(RS_TY_U64), offset(a.w, i * 8), 0);
            Wire bv = load(scalar(RS_TY_U64), offset(b.w, i * 8), 0);
            store(scalar(RS_TY_U64), offset(dest, i * 8), 0,
                  op2(OP_ADD, av, bv));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_mul_epu32")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < 2; i++) {
            Wire av = load(scalar(RS_TY_U32), offset(a.w, i * 8), 0);
            Wire bv = load(scalar(RS_TY_U32), offset(b.w, i * 8), 0);
            Wire au = convert(l, scalar(RS_TY_U64),
                              value(scalar(RS_TY_U32), av)).w;
            Wire bu = convert(l, scalar(RS_TY_U64),
                              value(scalar(RS_TY_U32), bv)).w;
            store(scalar(RS_TY_U64), offset(dest, i * 8), 0,
                  op2(OP_MUL, au, bu));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_mullo_epi32")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < 4; i++) {
            Wire av = load(scalar(RS_TY_U32), offset(a.w, i * 4), 0);
            Wire bv = load(scalar(RS_TY_U32), offset(b.w, i * 4), 0);
            Wire au = convert(l, scalar(RS_TY_U64),
                              value(scalar(RS_TY_U32), av)).w;
            Wire bu = convert(l, scalar(RS_TY_U64),
                              value(scalar(RS_TY_U32), bv)).w;
            store(scalar(RS_TY_U32), offset(dest, i * 4), 0,
                  op2(OP_MUL, au, bu));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_slli_epi16") ||
        RS_STR_EQ(n, nl, "_mm_slli_epi32")) {
        unsigned w = RS_STR_EQ(n, nl, "_mm_slli_epi16") ? 2 : 4;
        RsTypeKind k = w == 2 ? RS_TY_U16 : RS_TY_U32;
        Value a = expression(l, args->items[0]);
        Wire sh = expression(l, args->items[1]).w;
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < 16 / w; i++) {
            Wire av = load(scalar(k), offset(a.w, i * w), 0);
            Wire wide = convert(l, scalar(RS_TY_U64),
                                value(scalar(k), av)).w;
            store(scalar(k), offset(dest, i * w), 0,
                  shift(OP_SHL, wide, sh));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_srli_epi32") ||
        RS_STR_EQ(n, nl, "_mm_srli_epi64")) {
        unsigned w = RS_STR_EQ(n, nl, "_mm_srli_epi32") ? 4 : 8;
        RsTypeKind k = w == 4 ? RS_TY_U32 : RS_TY_U64;
        Value a = expression(l, args->items[0]);
        Wire sh = expression(l, args->items[1]).w;
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < 16 / w; i++) {
            Wire av = load(scalar(k), offset(a.w, i * w), 0);
            store(scalar(k), offset(dest, i * w), 0,
                  shift(OP_LSR, av, sh));
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_shuffle_epi32")) {
        Value a = expression(l, args->items[0]);
        const RsExpr *imm = args->items[1];
        Wire dest = frame(l, rt);
        if (imm->kind == RS_EXPR_INT) {
            unsigned v = (unsigned)imm->u.int_lit.val;
            for (unsigned i = 0; i < 4; i++) {
                unsigned src = (v >> (2 * i)) & 3;
                copy_bytes(offset(dest, i * 4), offset(a.w, src * 4), 4);
            }
        } else {
            Wire immw = expression(l, imm).w;
            for (unsigned i = 0; i < 4; i++) {
                Wire src = op2(OP_AND, shift(OP_LSR_IMM, immw, 2 * i), num(3));
                Wire addr = op2(OP_ADD, a.w, op2(OP_MUL, src, num(4)));
                copy_bytes(offset(dest, i * 4), addr, 4);
            }
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_cvtsi128_si64")) {
        Value a = expression(l, args->items[0]);
        Wire v = load(scalar(RS_TY_U64), a.w, 0);
        return value(scalar(RS_TY_I64),
                     convert(l, scalar(RS_TY_I64),
                             value(scalar(RS_TY_U64), v)).w);
    }
    if (RS_STR_EQ(n, nl, "_mm_insert_epi64")) {
        Value a = expression(l, args->items[0]);
        Value v = expression(l, args->items[1]);
        Wire idx = expression(l, args->items[2]).w;
        Wire dest = frame(l, rt);
        copy_bytes(dest, a.w, 16);
        Wire lane = op2(OP_AND, idx, num(1));
        Wire addr = op2(OP_ADD, dest, op2(OP_MUL, lane, num(8)));
        Wire u64v = convert(l, scalar(RS_TY_U64), v).w;
        store(scalar(RS_TY_U64), addr, 0, u64v);
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_set_epi64x") ||
        RS_STR_EQ(n, nl, "_mm_set_epi32") ||
        RS_STR_EQ(n, nl, "_mm_set_epi16") ||
        RS_STR_EQ(n, nl, "_mm_set_epi8")) {
        unsigned w = nl > 16 ? 8 : nl > 15 ? 4 : nl > 14 ? 2 : 1;
        RsTypeKind k = w == 8 ? RS_TY_U64 : w == 4 ? RS_TY_U32 :
                       w == 2 ? RS_TY_U16 : RS_TY_U8;
        Wire dest = frame(l, rt);
        for (size_t a = 0; a < args->count; a++) {
            size_t dst = args->count - 1 - a;
            Wire v = convert(l, scalar(k),
                             expression(l, args->items[a])).w;
            store(scalar(k), offset(dest, (unsigned)(dst * w)), 0, v);
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_set1_epi64x") ||
        RS_STR_EQ(n, nl, "_mm_set1_epi32") ||
        RS_STR_EQ(n, nl, "_mm_set1_epi16")) {
        unsigned w = nl > 16 ? 8 : nl > 15 ? 4 : 2;
        RsTypeKind k = w == 8 ? RS_TY_U64 : w == 4 ? RS_TY_U32 : RS_TY_U16;
        Wire v = convert(l, scalar(k),
                         expression(l, args->items[0])).w;
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < 16 / w; i++)
            store(scalar(k), offset(dest, i * w), 0, v);
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm_extract_epi64") ||
        RS_STR_EQ(n, nl, "_mm256_extract_epi64")) {
        Value a = expression(l, args->items[0]);
        Wire idx = expression(l, args->items[1]).w;
        Wire addr = op2(OP_ADD, a.w, op2(OP_MUL, idx, num(8)));
        Wire qv = load(scalar(RS_TY_U64), addr, 0);
        Wire r64 = convert(l, scalar(RS_TY_I64),
                           value(scalar(RS_TY_U64), qv)).w;
        return value(scalar(RS_TY_I64), r64);
    }
    if (RS_STR_EQ(n, nl, "_mm256_permute2x128_si256")) {
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        const RsExpr *imm = args->items[2];
        Wire dest = frame(l, rt);
        for (unsigned lane = 0; lane < 2; lane++) {
            if (imm->kind == RS_EXPR_INT) {
                unsigned sel = ((unsigned)imm->u.int_lit.val >>
                                (lane * 4)) & 15;
                if (sel & 8) continue;
                Wire base = (sel & 2) ? b.w : a.w;
                Wire src = offset(base, (sel & 1) * 16);
                copy_bytes(offset(dest, lane * 16), src, 16);
            } else {
                Wire immw = expression(l, imm).w;
                Wire sel = op2(OP_AND, shift(OP_LSR_IMM, immw, lane * 4),
                               num(15));
                Wire base = mux(cmp(CC_EQ, op2(OP_AND, sel, num(2)), num(0)),
                                a.w, b.w);
                Wire off = op2(OP_MUL, op2(OP_AND, sel, num(1)), num(16));
                Wire zero = cmp(CC_NE, op2(OP_AND, sel, num(8)), num(0));
                for (unsigned j = 0; j < 16; j++) {
                    Wire v = load(scalar(RS_TY_U8),
                                  op2(OP_ADD, base,
                                      op2(OP_ADD, off, num(j))), 0);
                    store(scalar(RS_TY_U8), offset(dest, lane * 16 + j), 0,
                          mux(zero, num(0), v));
                }
            }
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm256_permute4x64_epi64")) {
        Value a = expression(l, args->items[0]);
        const RsExpr *imm = args->items[1];
        Wire dest = frame(l, rt);
        if (imm->kind == RS_EXPR_INT) {
            unsigned v = (unsigned)imm->u.int_lit.val;
            for (unsigned i = 0; i < 4; i++) {
                unsigned src = (v >> (2 * i)) & 3;
                copy_bytes(offset(dest, i * 8), offset(a.w, src * 8), 8);
            }
        } else {
            Wire immw = expression(l, imm).w;
            for (unsigned i = 0; i < 4; i++) {
                Wire src = op2(OP_AND, shift(OP_LSR_IMM, immw, 2 * i), num(3));
                Wire addr = op2(OP_ADD, a.w, op2(OP_MUL, src, num(8)));
                copy_bytes(offset(dest, i * 8), addr, 8);
            }
        }
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm256_broadcastsi128_si256")) {
        Value a = expression(l, args->items[0]);
        Wire dest = frame(l, rt);
        for (unsigned i = 0; i < 2; i++)
            copy_bytes(offset(dest, i * 16), a.w, 16);
        return value(rt, dest);
    }
    if (RS_STR_EQ(n, nl, "_mm256_unpacklo_epi8") ||
        RS_STR_EQ(n, nl, "_mm256_unpackhi_epi8")) {
        bool hi = RS_STR_EQ(n, nl, "_mm256_unpackhi_epi8");
        Value a = expression(l, args->items[0]);
        Value b = expression(l, args->items[1]);
        Wire dest = frame(l, rt);
        for (unsigned lane = 0; lane < 2; lane++) {
            for (unsigned i = 0; i < 8; i++) {
                unsigned src = lane * 16 + (hi ? i + 8 : i);
                Wire av = load(scalar(RS_TY_U8), offset(a.w, src), 0);
                Wire bv = load(scalar(RS_TY_U8), offset(b.w, src), 0);
                store(scalar(RS_TY_U8),
                      offset(dest, lane * 16 + 2 * i), 0, av);
                store(scalar(RS_TY_U8),
                      offset(dest, lane * 16 + 2 * i + 1), 0, bv);
            }
        }
        return value(rt, dest);
    }
    cf_micro_diag_error_at(e->span.line, e->span.col,
                           "unhandled SIMD intrinsic '%.*s'", (int)nl, n);
    return unit();
}

static Value lower_indirect_call(Lower *l, const RsExpr *e, Type ret) {
    /* Calling a capture-moving closure (FnOnce) through a variable
     * consumes the closure value: captures moved into the body drop
     * there, so the binding must not drop them again at scope end. */
    if (e->u.call.callee_expr &&
        e->u.call.callee_expr->kind == RS_EXPR_VAR) {
        const RsExpr *cv9 = e->u.call.callee_expr;
        int li9 = -1;
        if (cv9->binding != (unsigned)-1 && cv9->binding < l->count &&
            rs_slice_eq(l->local_names[cv9->binding], l->local_name_lens[cv9->binding], cv9->u.var.name, cv9->u.var.len))
            li9 = (int)cv9->binding;
        else
            li9 = find_local_binding(l, cv9->u.var.name, cv9->u.var.len);
        if (li9 >= 0 && (unsigned)li9 < l->count &&
            l->locals[li9].fn_id > 0 &&
            (size_t)(l->locals[li9].fn_id - 1) < l->mod->fn_count &&
            l->mod->fns[l->locals[li9].fn_id - 1].closure_moves_capture) {
            live_clear_binding(l, l->locals[li9]);
            /* Captures were forwarded from host locals by name: those
             * must not drop again either. */
            const RsFn *tfn9 = &l->mod->fns[l->locals[li9].fn_id - 1];
            size_t cap09 = tfn9->param_count >= tfn9->closure_cap_count
                               ? tfn9->param_count - tfn9->closure_cap_count
                               : 0;
            for (size_t pi9 = cap09; pi9 < tfn9->param_count; pi9++) {
                const RsParam *cp9 = &tfn9->params[pi9];
                if (cp9->is_ref || cp9->name_len == 0) continue;
                int ci9 = find_local_binding(l, cp9->name, cp9->name_len);
                if (ci9 >= 0 && (unsigned)ci9 < l->count)
                    live_clear_binding(l, l->locals[ci9]);
            }
        }
    }
    /* A local bound directly to a function item (including a closure
     * literal, possibly block-wrapped) calls it directly when it has no
     * captures to forward. */
    if (e->u.call.callee_expr && e->u.call.callee_expr->kind == RS_EXPR_VAR &&
        e->u.call.callee_expr->binding < l->count) {
        /* The checker may have rewritten the callee name to a monomorphized
         * instance (generic fn bound as a value); prefer that over the
         * template recorded on the binding. */
        const RsFn *tfn9 = NULL;
        int nfid = find_fn_idx(l->mod, e->u.call.callee_expr);
        if (nfid >= 0 && l->mod->fns[nfid].closure_cap_count == 0 &&
            l->mod->fns[nfid].type_param_count == 0) {
            tfn9 = &l->mod->fns[nfid];
        } else {
            Binding *bp = &l->locals[e->u.call.callee_expr->binding];
            if (bp->fn_id > 0)
                tfn9 = &l->mod->fns[bp->fn_id - 1];
        }
        if (tfn9) {
            /* A trait method used as a value (`let g = Foo::foo;`)
             * binds the trait declaration fn, whose body is empty:
             * dispatch to the impl for the first argument's pointee
             * type instead of invoking the declaration. */
            const RsFn *use9 = tfn9;
            if (tfn9->closure_cap_count == 0 &&
                e->u.call.args.count >= 1) {
                size_t cut9 = tfn9->name_len;
                for (size_t ci9 = 0; ci9 + 1 < tfn9->name_len; ci9++)
                    if (tfn9->name[ci9] == '_' && tfn9->name[ci9 + 1] == '_') {
                        cut9 = ci9;
                        break;
                    }
                bool traitish9 =
                    (cut9 < tfn9->name_len &&
                     rs_find_trait(l->mod, tfn9->name, cut9) >= 0) ||
                    tfn9->is_trait_impl;
                if (cut9 < tfn9->name_len && traitish9) {
                    const RsExpr *a0e = e->u.call.args.items[0];
                    Type a0t = expr_type(a0e);
                    const char *tn9 = NULL;
                    size_t tl9 = 0;
                    if (a0t.kind == RS_TY_PTR && a0t.id >= 0 &&
                        (size_t)a0t.id < l->mod->ptr_count) {
                        int esid = l->mod->ptrs[a0t.id].elem_struct_id;
                        RsTypeKind ek = l->mod->ptrs[a0t.id].elem_type;
                        if (ek == RS_TY_STRUCT && esid >= 0 &&
                            (size_t)esid < l->mod->struct_count) {
                            tn9 = l->mod->structs[esid].name;
                            tl9 = l->mod->structs[esid].name_len;
                        } else if (ek == RS_TY_ENUM && esid >= 0 &&
                                   (size_t)esid < l->mod->enum_count) {
                            tn9 = l->mod->enums[esid].name;
                            tl9 = l->mod->enums[esid].name_len;
                        }
                    } else if (a0t.kind == RS_TY_STRUCT && a0t.id >= 0 &&
                               (size_t)a0t.id < l->mod->struct_count) {
                        tn9 = l->mod->structs[a0t.id].name;
                        tl9 = l->mod->structs[a0t.id].name_len;
                    }
                    if (tn9 && !(rs_slice_eq(tn9, tl9, tfn9->name, cut9))) {
                        size_t mcut9 = cut9;
                        for (size_t ci9 = cut9 + 2; ci9 + 1 < tfn9->name_len; ci9++)
                            if (tfn9->name[ci9] == '_' &&
                                tfn9->name[ci9 + 1] == '_')
                                mcut9 = ci9;
                        const char *mn9 = tfn9->name + mcut9 + 2;
                        size_t ml9 = tfn9->name_len - mcut9 - 2;
                        if (tl9 + 2 + ml9 < 1024) {
                            char mm9[1024];
                            int mnn9 = snprintf(mm9, sizeof(mm9), "%.*s__%.*s",
                                                (int)tl9, tn9, (int)ml9, mn9);
                            const RsFn *impl9 = NULL;
                            if (mnn9 > 0) {
                                for (size_t fi9 = 0; fi9 < l->mod->fn_count; fi9++) {
                                    const RsFn *cf9 = &l->mod->fns[fi9];
                                    if (cf9->name_len == (size_t)mnn9 &&
                                        memcmp(cf9->name, mm9, (size_t)mnn9) == 0 &&
                                        cf9->is_trait_impl &&
                                        cf9->param_count ==
                                            e->u.call.args.count) {
                                        impl9 = cf9;
                                        break;
                                    }
                                }
                            }
                            if (impl9 && impl9->param_count ==
                                             e->u.call.args.count)
                                use9 = impl9;
                        }
                    }
                }
            }
            /* invoke forwards captures by reference from the current
             * locals, so captured closures called through their binding
             * can (and must) be invoked directly. */
            Value rv = invoke(l, use9, NULL, &e->u.call.args);
            if (rv.type.kind != ret.kind || rv.type.id != ret.id)
                return convert(l, ret, rv);
            return rv;
        }
    }
    Value tv = expression(l, e->u.call.callee_expr);
    bool dyn_recovered9 = false;
    Type dyn_recovered_ret9 = type(RS_TY_VOID, -1);
    /* Unwrap Box/Arc/Rc layers to reach the dyn value (direct calls
     * on Arc<Box<dyn Fn>> arrive still wrapped). */
    for (int unwrap9 = 0; unwrap9 < 4; unwrap9++) {
        if (tv.type.kind != RS_TY_STRUCT || tv.type.id < 0 ||
            (size_t)tv.type.id >= l->mod->struct_count)
            break;
        const RsStructDef *csd = &l->mod->structs[tv.type.id];
        if (csd->field_count != 1) break;
        if (csd->fields[0].type == RS_TY_DYN &&
            csd->fields[0].struct_id >= 0) {
            Type dt = field_type(&csd->fields[0]);
            tv = fetch(l, dt, tv.w, (int)layout(l, tv.type).offsets[0]);
            break;
        }
        if ((lower_container_name_starts(csd->name, csd->name_len, "Arc") ||
             lower_container_name_starts(csd->name, csd->name_len, "Rc")) &&
            csd->template_arg_count >= 1) {
            Type it9 = type(csd->template_args[0], csd->template_arg_sids[0]);
            it9.elem = csd->template_arg_elem_types[0];
            it9.elem_id = csd->template_arg_elem_sids[0];
            it9.len = csd->template_arg_array_lens[0];
            Wire ptr9 = load(scalar(RS_TY_PTR), tv.w, 0);
            tv = fetch(l, it9, ptr9, 0);
            continue;
        }
        if (lower_container_name_starts(csd->name, csd->name_len, "Box") &&
            csd->template_arg_count >= 1) {
            Type it9 = type(csd->template_args[0], csd->template_arg_sids[0]);
            it9.elem = csd->template_arg_elem_types[0];
            it9.elem_id = csd->template_arg_elem_sids[0];
            it9.len = csd->template_arg_array_lens[0];
            Type ft9 = it9;
            {
                Type fld9 = field_type(&csd->fields[0]);
                if (fld9.kind == RS_TY_PTR && fld9.id >= 0 &&
                    (size_t)fld9.id < l->mod->ptr_count &&
                    l->mod->ptrs[fld9.id].elem_type == RS_TY_DYN)
                    ft9 = type(RS_TY_DYN, l->mod->ptrs[fld9.id].elem_struct_id);
                else if (fld9.kind == RS_TY_DYN)
                    ft9 = fld9;
            }
            if (ft9.kind == RS_TY_PTR && ft9.id >= 0 &&
                (size_t)ft9.id < l->mod->ptr_count &&
                l->mod->ptrs[ft9.id].elem_type == RS_TY_DYN)
                ft9 = type(RS_TY_DYN, l->mod->ptrs[ft9.id].elem_struct_id);
            if (record(l, it9) || ft9.kind == RS_TY_DYN) {
                tv = fetch(l, ft9, tv.w, (int)layout(l, tv.type).offsets[0]);
                continue;
            }
            {
                /* Placeholder Box__ptr instance (dyn pointee type lost
                 * during Arc inference): recover the dyn def by
                 * matching the call signature. */
                int found9 = -1, nfound9 = 0;
                Type eret9 = expr_type(e);
                for (size_t di9 = 0; di9 < l->mod->dyn_count; di9++) {
                    const RsDynDef *dd9 = &l->mod->dyns[di9];
                    if (!dd9->is_fn) continue;
                    if (dd9->fn_arg_count != e->u.call.args.count) continue;
                    if (!rs_type_is_unresolved(dd9->fn_ret_type) &&
                        !rs_type_is_unresolved(eret9.kind) &&
                        dd9->fn_ret_type != eret9.kind) continue;
                    found9 = (int)di9;
                    nfound9++;
                }
                if (nfound9 == 1) {
                    Wire cell9 = load(scalar(RS_TY_PTR), tv.w,
                                      (int)layout(l, tv.type).offsets[0]);
                    tv = fetch(l, type(RS_TY_DYN, found9), cell9, 0);
                    continue;
                }
                if (nfound9 == 0) {
                    /* No dyn def was ever interned (the Box pointee
                     * type was lost as a placeholder): recover by
                     * interning an Fn dyn def from a candidate callee
                     * signature; the hi-word dispatch below still pins
                     * the exact function. */
                    /* The call-site expected type is unreliable here
                     * (it carries the wrapper instance type), so select
                     * by arity only, preferring closure fns; the
                     * hi-word dispatch pins the exact callee. */
                    int cand9 = -1, cand_any9 = -1;
                    for (size_t fi9 = 0; fi9 < l->mod->fn_count; fi9++) {
                        const RsFn *cf9 = &l->mod->fns[fi9];
                        if (l->fn_core[fi9] < 0) continue;
                        if (cf9->is_test) continue;
                        size_t ca9 = (cf9->param_count >= cf9->closure_cap_count)
                                         ? (cf9->param_count - cf9->closure_cap_count)
                                         : 0;
                        if (ca9 != e->u.call.args.count) continue;
                        if (cand_any9 < 0) cand_any9 = (int)fi9;
                        if (cf9->closure_cap_count > 0) {
                            cand9 = (int)fi9;
                            break;
                        }
                    }
                    if (cand9 < 0) cand9 = cand_any9;
                    if (cand9 >= 0) {
                        const RsFn *cf9 = &l->mod->fns[cand9];
                        size_t ca9 = (cf9->param_count >= cf9->closure_cap_count)
                                         ? (cf9->param_count - cf9->closure_cap_count)
                                         : 0;
                        RsTypeKind atys9[MAX_CALL_ARGS];
                        int asids9[MAX_CALL_ARGS];
                        for (size_t pi9 = 0; pi9 < ca9 && pi9 < MAX_CALL_ARGS; pi9++) {
                            Type pt9 = param_type(&cf9->params[pi9]);
                            atys9[pi9] = pt9.kind;
                            asids9[pi9] = pt9.id;
                        }
                        int did9 = rs_intern_dyn_ex(
                            l->mod, "Fn", 2, false, true, atys9, asids9, ca9,
                            cf9->ret_type, cf9->ret_struct_id);
                        if (did9 >= 0) {
                            dyn_recovered9 = true;
                            dyn_recovered_ret9 =
                                type(cf9->ret_type, cf9->ret_struct_id);
                            Wire cell9 = load(scalar(RS_TY_PTR), tv.w,
                                              (int)layout(l, tv.type).offsets[0]);
                            tv = fetch(l, type(RS_TY_DYN, did9), cell9, 0);
                            continue;
                        }
                    }
                }
            }
        }
        break;
    }
    if (tv.type.kind == RS_TY_DYN && tv.type.id >= 0 &&
        (size_t)tv.type.id < l->mod->dyn_count) {
        const RsDynDef *dd = &l->mod->dyns[tv.type.id];
        const char *dn = dd->trait_name;
        size_t dl = dd->trait_len;
        const char *seg = dn;
        size_t sl = dl;
        for (size_t k = 0; k + 1 < dl; k++) {
            if (dn[k] == '_' && dn[k + 1] == '_') {
                seg = dn + k + 2;
                sl = dl - k - 2;
                k += 1;
            }
        }
        bool fn_trait =


            (RS_STR_EQ(seg, sl, "Fn")) ||
            (RS_STR_EQ(seg, sl, "FnMut")) ||
            (RS_STR_EQ(seg, sl, "FnOnce"));
        if (fn_trait) {
            /* The checker types Box<dyn Fn> calls from the Box
             * instance when the signature is captured; prefer the
             * signature return type so hidden-dest computation and
             * argv layout match the closure ABI. */
            if (dyn_recovered9)
                ret = dyn_recovered_ret9;
            else if (dd->is_fn && !rs_type_is_unresolved(dd->fn_ret_type))
                ret = type(dd->fn_ret_type, dd->fn_ret_sid);
            size_t argc = e->u.call.args.count;
            Value argvals[MAX_CALL_ARGS];
            if (argc > MAX_CALL_ARGS)
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "too many dyn callable arguments");
            for (size_t i = 0; i < argc; i++)
                argvals[i] = expression(l, e->u.call.args.items[i]);
            Binding result = ret.kind == RS_TY_VOID ? (Binding){0} : temporary(l, ret);
            Wire dest = indirect_result(l, ret) ? frame(l, ret) : WIRE_NONE;

            unsigned end = label();
            for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
                const RsFn *cf = &l->mod->fns[fi];
                if (l->fn_core[fi] < 0) continue;
                if (cf->is_test) continue;
                size_t call_arity = (cf->param_count >= cf->closure_cap_count)
                                        ? (cf->param_count - cf->closure_cap_count) : 0;
                if (call_arity != argc) continue;
                /* Return types must agree, treating unresolved and
                 * same-family numeric returns as wildcards (inferred
                 * closure returns are often recorded loosely). */

                bool ret_ok9 = cf->ret_type == dd->fn_ret_type &&
                    (cf->ret_struct_id == dd->fn_ret_sid ||
                     !(cf->ret_type == RS_TY_STRUCT || cf->ret_type == RS_TY_ENUM ||
                       cf->ret_type == RS_TY_PTR || cf->ret_type == RS_TY_SLICE ||
                       cf->ret_type == RS_TY_ARRAY || cf->ret_type == RS_TY_TUPLE));
                bool ret_num9 = cf->ret_type >= RS_TY_BOOL && cf->ret_type <= RS_TY_F64 &&
                    dd->fn_ret_type >= RS_TY_BOOL && dd->fn_ret_type <= RS_TY_F64;
                if (!dyn_recovered9 && !ret_ok9 && !ret_num9 &&
                    !rs_type_is_unresolved(cf->ret_type) &&
                    !rs_type_is_unresolved(dd->fn_ret_type) &&
                    (dd->is_fn || dd->fn_ret_type != RS_TY_VOID))
                    continue;
                /* An unresolved parameter type is a wildcard: the
                 * closure param type is inferred from the expected
                 * dyn Fn bound, which may not have been recorded on
                 * the closure fn itself. The tv.hi index check below
                 * still pins the exact callee. */
                 bool bad_sig = false;

                 for (size_t pi = 0; pi < cf->param_count; pi++) {
                     RsTypeKind ptk = cf->params[pi].type;

                    if ((ptk == RS_TY_STRUCT || ptk == RS_TY_ENUM ||
                         ptk == RS_TY_PTR || ptk == RS_TY_SLICE) &&
                        cf->params[pi].struct_id < 0) {
                        /* Struct-like types without an id are still allowed for
                         * scalars only; unresolved placeholders are skipped. */
                    }
                    if (pi < dd->fn_arg_count && !rs_type_is_unresolved(cf->params[pi].type)) {
                        Type ct = param_type(&cf->params[pi]);
                        Type dt = type(dd->fn_arg_types[pi],
                                       dd->fn_arg_sids[pi]);
                        if (ct.kind != dt.kind &&
                            !rs_int_type_alias(ct.kind, dt.kind)) {
                            bad_sig = true;
                            break;
                        }
                        if ((ct.kind == RS_TY_STRUCT ||
                             ct.kind == RS_TY_ENUM ||
                             ct.kind == RS_TY_PTR ||
                             ct.kind == RS_TY_SLICE) &&
                            ct.id != dt.id) {
                            bad_sig = true;
                            break;
                        }
                    }
                }

                if (dyn_recovered9) bad_sig = false;
                if (bad_sig) continue;
                unsigned next = label();
                branch(OP_BRNZ, cmp(CC_NE, tv.hi, num((uint64_t)fi + 1)), next);
                Wire argv[MAX_CALL_ARGS];
                unsigned n = 0;
                bool hidden = indirect_result(l, ret);
                if (hidden) argv[n++] = dest;
                for (size_t i = 0; i < argc; i++) {
                    Type pt = param_type(&cf->params[i]);
                    Value av = rs_type_is_unresolved(pt.kind) ? argvals[i] : convert(l, pt, argvals[i]);
                    if (cf->params[i].is_ref && !record(l, pt) &&
                        pt.kind != RS_TY_SLICE &&
                        !ref_pointee_matches(l, pt, av.type)) {
                        Wire tmp = frame(l, pt);
                        put(l, tmp, 0, av);
                        av.w = tmp;
                    }
                    if (n + 1 + pair(pt) > MAX_CALL_ARGS)
                        cf_micro_diag_error_at(e->span.line, e->span.col,
                                               "too many dyn callable arguments");
                    argv[n++] = av.w;
                    if (pair(pt)) argv[n++] = av.hi;
                }
                /* Env base for env-converted captures is tv.w (the
                 * dyn env pointer) in both dyn layouts. */
                Wire envbase9 = tv.w;
                for (size_t ci = 0; ci < cf->closure_cap_count; ci++) {
                    const RsParam *p = &cf->params[call_arity + ci];
                    Type ct = param_type(p);
                    if (n + 1 + pair(ct) > MAX_CALL_ARGS)
                        cf_micro_diag_error_at(e->span.line, e->span.col,
                                               "too many dyn closure captures");
                    if (p->env_capture) {
                        /* Env-converted capture: param is by-ref into
                         * the env slot (16B stride in the dyn env). */
                        argv[n++] = offset(envbase9, (unsigned)(ci * 16));
                        continue;
                    }
                    Value cv = iter_load_value(l, tv.w, (unsigned)(ci * 16), ct);
                    argv[n++] = cv.w;
                    if (pair(ct)) argv[n++] = cv.hi;
                }
                Wire w = call_resolved(l, (int)fi,
                                       hidden ? scalar(RS_TY_VOID) : ret,
                                       argv, n);
                if (ret.kind != RS_TY_VOID && !hidden) {
                    if (result.value.type.kind == RS_TY_VOID)
                        result = direct(value(ret, fp(ret) ? w : narrow(ret, w)));
                    else
                        set(l, result, value(ret, fp(ret) ? w : narrow(ret, w)));
                }
                jump(end);
                mark(next);
            }
            fail(l, e->span.line);
            mark(end);
            if (indirect_result(l, ret)) return fetch(l, ret, dest, 0);
            if (ret.kind == RS_TY_VOID) return unit();
            return result.value.type.kind == RS_TY_VOID
                       ? default_value(l, ret) : get(l, result);
        }
    }
    /* A callable reached through a reference (`f: &mut F`) is a pointer to
     * the function pointer: load the function address before calling. */
    for (int depth = 0; depth < 4 && tv.type.kind == RS_TY_PTR &&
                        tv.type.id >= 0 && (size_t)tv.type.id < l->mod->ptr_count;
         depth++) {
        const RsPtrDef *pd = &l->mod->ptrs[tv.type.id];
        if (pd->is_fn || pd->elem_type != RS_TY_PTR || pd->elem_struct_id < 0 ||
            (size_t)pd->elem_struct_id >= l->mod->ptr_count ||
            !l->mod->ptrs[pd->elem_struct_id].is_fn)
            break;
        tv.w = load(scalar(RS_TY_PTR), tv.w, 0);
        tv.type = type(RS_TY_PTR, pd->elem_struct_id);
    }
    if (tv.type.kind != RS_TY_PTR || tv.type.id < 0 ||
        (size_t)tv.type.id >= l->mod->ptr_count ||
        !l->mod->ptrs[tv.type.id].is_fn) {
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
        if (ret.kind == RS_TY_VOID) return unit();
        if (record(l, ret)) {
            Wire d = frame(l, ret);
            copy_bytes(d, WIRE_NONE, layout(l, ret).size);
            return value(ret, d);
        }
        return (Value){ret, num(0), pair(ret) ? num(0) : WIRE_NONE};
    }
    const RsPtrDef *fpd = &l->mod->ptrs[tv.type.id];
    Wire argv[MAX_CALL_ARGS];
    Type atypes[MAX_CALL_ARGS];
    unsigned n = 0;
    bool hidden = indirect_result(l, ret);
    Wire dest = WIRE_NONE;
    if (hidden) {
        dest = frame(l, ret);
        argv[n] = dest;
        atypes[n] = scalar(RS_TY_PTR);
        n++;
    }
    for (size_t i = 0; i < e->u.call.args.count && i < fpd->fn_arg_count; i++) {
        const RsExpr *ae = e->u.call.args.items[i];
        Type pt = type(fpd->fn_arg_types[i], fpd->fn_arg_sids[i]);
        /* Fn-ptr defs synthesized from bound signatures can carry
         * UNKNOWN arg types; typed_expr would zero (or deref) the
         * argument. Pass the evaluated argument through unchanged. */
        if (rs_type_is_unresolved(pt.kind)) {
            Value vraw9 = expression(l, ae);
            argv[n] = vraw9.w;
            atypes[n++] = scalar(RS_TY_PTR);
            if (pair(vraw9.type)) {
                argv[n] = vraw9.hi;
                atypes[n++] = scalar(RS_TY_PTR);
            }
            continue;
        }
        Value v;
        if (pt.kind == RS_TY_SLICE && pair(pt)) {
            v = typed_expr(l, ae, pt);
            argv[n] = v.w; atypes[n++] = part(pt, 0);
            argv[n] = v.hi; atypes[n++] = part(pt, 1);
        } else if (record(l, pt)) {
            v = typed_expr(l, ae, pt);
            argv[n] = v.w;
            atypes[n] = scalar(RS_TY_PTR);
            n++;
        } else {
            v = typed_expr(l, ae, pt);
            if (pair(pt)) {
                argv[n] = v.w; atypes[n++] = part(pt, 0);
                argv[n] = v.hi; atypes[n++] = part(pt, 1);
            } else {
                argv[n] = v.w;
                atypes[n] = pt;
                n++;
            }
        }
    }
    unsigned gp = 0, floats = 0;
    for (unsigned i = 0; i < n; i++) {
        uint8_t fl = flags(atypes[i]) & (FLAG_FLOAT | FLAG_F32);
        unsigned idx = (fl & FLAG_FLOAT) ? floats++ : gp++;
        unsigned bytes = cf_type_size(abi_type(atypes[i]));
        Wire arg = node(OP_ARG, fl, idx, argv[i], WIRE_NONE, WIRE_NONE, bytes);
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    Type ret_abi = hidden ? scalar(RS_TY_VOID) : ret;
    int32_t rkind = ret_abi.kind == RS_TY_VOID ? 0
                  : fp(ret_abi) ? (ret_abi.kind == RS_TY_F32 ? 3 : 2) : 1;
    l->core->has_calls = true;
    Wire w = node(OP_CALL_IND, flags(ret_abi), (uint8_t)n, tv.w,
                  WIRE_NONE, WIRE_NONE, rkind);
    g_cf.nodes[w].next = 0;
    if (hidden) return fetch(l, ret, dest, 0);
    if (ret.kind == RS_TY_VOID) return unit();
    return value(ret, fp(ret) ? w : narrow(ret, w));
}

static bool expr_is_box_new(const RsExpr *e) {
    return e && e->kind == RS_EXPR_PATH && e->u.path.is_call &&
           RS_STR_EQ(e->u.path.member, e->u.path.member_len, "new") &&
           RS_STR_PREFIX(e->u.path.type_name, e->u.path.type_len, "Box") &&
           (e->u.path.type_len == 3 || e->u.path.type_name[3] == '_');
}

static Value expression(Lower *l, const RsExpr *e) {

    if (!e) return unit();
    l->span = e->span;
    s_cur_line = e->span.line;
    if (CF_DEBUG) CF_DEBUG->current.line = e->span.line;
    Type t = expr_type(e);
    if (e->constant && const_is_storage_static(l, e->constant - 1)) {
        Wire addr = static_global_addr(l, e->constant - 1);
        /* Slice/array-backed statics store the array inline at addr;
         * reads hand out (addr, len) fat values over that storage. */
        bool want_len = t.kind == RS_TY_SLICE;
        if (t.kind == RS_TY_PTR && t.id >= 0 &&
            (size_t)t.id < l->mod->ptr_count &&
            l->mod->ptrs[t.id].elem_type == RS_TY_SLICE)
            want_len = true;
        if (want_len)
            return (Value){t, addr,
                           num((int64_t)static_array_len(l, e->constant - 1))};
        if (t.kind == RS_TY_PTR && t.id >= 0 &&
            (size_t)t.id < l->mod->ptr_count &&
            l->mod->ptrs[t.id].elem_type == RS_TY_ARRAY)
            return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN || is_fat_ptr(t)) ? fetch(l, t, addr, 0) : value(t, addr);
        return fetch(l, t, addr, 0);
    }
    if (e->constant) {
        unsigned i = e->constant - 1;
        if (l->evaluating[i]) cf_micro_diag_error_at(e->span.line, e->span.col, "cyclic constant");
        l->evaluating[i] = true;
        const RsExpr *cv = l->mod->consts[i].value;
            if (cv && cv->kind == RS_EXPR_IF) {
            }
        if (t.kind == RS_TY_ARRAY || t.kind == RS_TY_SLICE) {
            size_t count = 0;
            Wire lit = constant_literal(l, t, cv, &count);
            if (lit != WIRE_NONE) {
                Value v = value(t, lit);
                if (t.kind == RS_TY_SLICE) v.hi = num((int64_t)count);
                l->evaluating[i] = false;
                return v;
            }
        }
        Wire table = t.kind == RS_TY_ARRAY ? constant_array(l, t, cv) : WIRE_NONE;
        if (table == WIRE_NONE &&
            (t.kind == RS_TY_ARRAY || t.kind == RS_TY_SLICE)) {
            size_t est = const_array_estimate(l, cv, 0);
            if (t.kind == RS_TY_ARRAY && t.len > est) est = t.len;
            /* Pointer-bearing static tables cannot be encoded in the literal
             * pool, and materializing every entry would exhaust the netlist
             * node budget. Keep an explicit empty value instead. Large
             * tables (e.g. ripgrep's FLAGS) must still materialize when
             * the remaining node budget allows it. */
            if (est > 64 &&
                (est > 4096 ||
                 g_cf.node_count + est * 256 > MAX_NODES)) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_SLICE, e->span);
                l->evaluating[i] = false;
                return default_value(l, t);
            }
        }
        Value v;
        if (table != WIRE_NONE) {
            v = value(t, table);
        } else {
            /* Constant bodies are checked in their own lexical scope, so
             * their local bindings start at zero. Evaluate them with a
             * temporary empty local table so they cannot alias the enclosing
             * function's locals. */
            unsigned saved_count = l->count;
            Binding saved_locals[256];
            const char *saved_names[256];
            size_t saved_name_lens[256];
            for (unsigned si = 0; si < saved_count; si++) {
                saved_locals[si] = l->locals[si];
                saved_names[si] = l->local_names[si];
                saved_name_lens[si] = l->local_name_lens[si];
            }
            l->count = 0;
            v = typed_expr(l, cv, t);
            l->count = saved_count;
            for (unsigned si = 0; si < saved_count; si++) {
                l->locals[si] = saved_locals[si];
                l->local_names[si] = saved_names[si];
                l->local_name_lens[si] = saved_name_lens[si];
            }
        }
        l->evaluating[i] = false;
        return v;
    }
    switch (e->kind) {
    case RS_EXPR_INT: {
        if (t.kind == RS_TY_INFER) t = scalar(RS_TY_I64);
        Wire w = num(e->u.int_lit.val);
        if (wide(t)) return (Value){t, w, num(0)};
        return value(t, narrow(t, w));
    }
    case RS_EXPR_FLOAT: {
        if (e->u.float_lit.suffix == RS_TY_F16 || t.kind == RS_TY_F16)
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "f16 literal requires binary16 lowering");
        if (e->u.float_lit.exact || t.kind == RS_TY_F128)
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "f128 literal requires binary128 lowering");
        if (t.kind == RS_TY_INFER) t = scalar(RS_TY_F64);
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
        bool raw = bytes ? e->u.bstr_lit.is_raw : e->u.str_lit.is_raw;
        if (raw) {
            memcpy(data, s, n);
            len = n;
        } else {
            for (size_t i = 0; i < n;) {

                if (s[i] == '\\' && i + 1 < n &&

                    (s[i + 1] == '\n' || s[i + 1] == '\r')) {

                    /* Line continuation emits nothing. */

                    i += 2;

                    if (s[i - 1] == '\r' && i < n && s[i] == '\n') i++;

                    while (i < n && (s[i] == ' ' || s[i] == '\t' ||

                                  s[i] == '\n' || s[i] == '\r'))

                        i++;

                    continue;

                }

                if (!bytes && s[i] == '\\' && i + 1 < n && s[i + 1] == 'u') {
                    /* \u{...} / \uXXXX: decode codepoint as UTF-8. */
                    size_t j = i + 2;
                    uint32_t cp = 0;
                    if (j < n && s[j] == '{') {
                        j++;
                        while (j < n && s[j] != '}') {
                            int hv = rs_hex_val(s[j]);
                            if (hv < 0) break;
                            cp = cp * 16 + (uint32_t)hv;
                            j++;
                        }
                        if (j < n) j++;
                    } else {
                        for (int k2 = 0; k2 < 4 && j < n; k2++, j++) {
                            int hv = rs_hex_val(s[j]);
                            if (hv < 0) break;
                            cp = cp * 16 + (uint32_t)hv;
                        }
                        j--;
                    }
                    if (cp < 0x80) {
                        data[len++] = (char)cp;
                    } else if (cp < 0x800) {
                        data[len++] = (char)(0xC0 | (cp >> 6));
                        data[len++] = (char)(0x80 | (cp & 63));
                    } else if (cp < 0x10000) {
                        data[len++] = (char)(0xE0 | (cp >> 12));
                        data[len++] = (char)(0x80 | ((cp >> 6) & 63));
                        data[len++] = (char)(0x80 | (cp & 63));
                    } else {
                        data[len++] = (char)(0xF0 | (cp >> 18));
                        data[len++] = (char)(0x80 | ((cp >> 12) & 63));
                        data[len++] = (char)(0x80 | ((cp >> 6) & 63));
                        data[len++] = (char)(0x80 | (cp & 63));
                    }
                    i = j;
                    continue;
                }
                data[len++] = unescape(l, s, n, &i);

                i++;

            }
        }
        Wire ptr = literal(data, len);
        if (!bytes) return (Value){t, ptr, num(len)};
        return (Value){t, ptr, num(len)};
    }
    case RS_EXPR_VAR: {
        if ((RS_STR_EQ(e->u.var.name, e->u.var.len, "_MM_HINT_T0") ||
             RS_STR_EQ(e->u.var.name, e->u.var.len, "_MM_HINT_T1") ||
             RS_STR_EQ(e->u.var.name, e->u.var.len, "_MM_HINT_T2") ||
             RS_STR_EQ(e->u.var.name, e->u.var.len, "_MM_HINT_NTA"))) {
            int64_t hv = 0;
            if (RS_STR_EQ(e->u.var.name, e->u.var.len, "_MM_HINT_T0")) hv = 1;
            else if (RS_STR_EQ(e->u.var.name, e->u.var.len, "_MM_HINT_T1")) hv = 2;
            else if (RS_STR_EQ(e->u.var.name, e->u.var.len, "_MM_HINT_T2")) hv = 3;
            if (t.kind == RS_TY_INFER || rs_type_is_unresolved(t.kind))
                t = scalar(RS_TY_I32);
            return value(t, narrow(t, num(hv)));
        }
        bool bound = e->binding < l->count &&
                     rs_slice_eq(l->local_names[e->binding], l->local_name_lens[e->binding], e->u.var.name, e->u.var.len);
            /* Statics whose checker binding does not resolve to a
             * lowering local (constant flag lost through mono /
             * macro cloning): read the static storage directly
             * instead of defaulting. Locals shadowing the name are
             * bound above and never reach here. */
            {
                int cid9 = rs_find_const(l->mod, e->u.var.name, e->u.var.len);
                if (cid9 >= 0 && const_is_storage_static(l, (unsigned)cid9)) {
                    Wire saddr9 = static_global_addr(l, (unsigned)cid9);
                    bool want_len9 = t.kind == RS_TY_SLICE;
                    if (t.kind == RS_TY_PTR && t.id >= 0 &&
                        (size_t)t.id < l->mod->ptr_count &&
                        l->mod->ptrs[t.id].elem_type == RS_TY_SLICE)
                        want_len9 = true;
                    if (want_len9)
                        return (Value){t, saddr9,
                                       num((int64_t)static_array_len(l, (unsigned)cid9))};
                    return fetch(l, t, saddr9, 0);
                }
            }
        if (!bound && e->binding == (unsigned)-1) {
            /* Plain const whose constant flag was lost (pattern
             * subexpressions, mono clones): materialize its value
             * instead of defaulting to a null wire. */
            int cid9 = rs_find_const(l->mod, e->u.var.name, e->u.var.len);
            if (cid9 >= 0 && l->mod->consts[cid9].value &&
                !l->evaluating[cid9]) {
                l->evaluating[cid9] = true;
                Value v9 = expression(l, l->mod->consts[cid9].value);
                l->evaluating[cid9] = false;
                if (!rs_type_is_unresolved(t.kind) && t.kind != RS_TY_VOID)
                    return convert(l, t, v9);
                return v9;
            }
        }
        if (!bound) {
            int fid = find_fn_idx(l->mod, e);
            if (fid >= 0) {
                Type at = t.kind == RS_TY_PTR ? t : scalar(RS_TY_PTR);
                /* A generic template referenced as a value (`let f1 = f;`)
                 * has no core of its own; calls are redirected to a
                 * monomorphized instance, so the value wire is unused. */
                if (l->mod->fns[fid].type_param_count > 0)
                    return value(at, num(0));
                if (l->fn_core[fid] >= 0) {
                    Wire a = node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE,
                                  WIRE_NONE, WIRE_NONE, l->fn_core[fid]);
                    return value(at, a);
                }
                int eid = extern_fn_id(l, &l->mod->fns[fid]);
                Wire a = node(OP_CORE_ADDR, FLAG_PURE, 1, WIRE_NONE,
                              WIRE_NONE, WIRE_NONE, eid);
                return value(at, a);
            }
            if ((RS_STR_PREFIX(e->u.var.name, e->u.var.len, "_rs_closure_")) ||
                (RS_STR_EQ(e->u.var.name, e->u.var.len, "core::mem::take")))
                return value(scalar(RS_TY_PTR), num(0));
        }
        if (e->binding == (unsigned)-1) {
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
            return default_value(l, t);
        }
        Binding b;
        if (bound) {
            b = l->locals[e->binding];
        } else {
            /* Checker binding indices for or-pattern arms need not
             * line up with lowering append order (the same name in
             * alternative 2 may carry a fresh index while its
             * canonical slot was pre-bound under alternative 1's
             * index). Fall back to the innermost live binding of
             * that name, which is the canonical slot. */
            int li9 = find_local_binding(l, e->u.var.name, e->u.var.len);
            if (li9 < 0) return default_value(l, t);
            b = l->locals[li9];
        }


        if (e->moves && b.live != WIRE_NONE) live_write(l, b.live, 0);
        return get(l, b);
    }
    case RS_EXPR_UNARY: {
        Value v = expression(l, e->u.unary.operand);
        if (e->u.unary.op == RS_UN_DEREF) {
            if (v.type.kind == RS_TY_STRUCT && v.type.id >= 0 &&
                (size_t)v.type.id < l->mod->struct_count) {
                const RsStructDef *bsd = &l->mod->structs[v.type.id];
                if ((lower_container_name_starts(bsd->name, bsd->name_len, "Mutex") ||
                     lower_container_name_starts(bsd->name, bsd->name_len, "RwLock") ||
                     lower_container_name_starts(bsd->name, bsd->name_len, "RefCell") ||
                     lower_container_name_starts(bsd->name, bsd->name_len, "Cell") ||
                     lower_container_name_starts(bsd->name, bsd->name_len, "Rc") ||
                     lower_container_name_starts(bsd->name, bsd->name_len, "Arc")) &&
                    bsd->template_arg_count >= 1) {
                    Wire handle = load(scalar(RS_TY_PTR), v.w, 0);
                    return fetch(l, t, handle, 0);
                }
                if (lower_container_name_starts(bsd->name, bsd->name_len, "Box") &&
                    bsd->field_count >= 1) {
                    /* Slice/dyn pointees keep their fat pair inline
                     * in the Box frame; sized pointees live at the
                     * heap pointer in word 0. */
                    Type bpt;
                    if (bsd->fields[0].type == RS_TY_DYN ||
                        bsd->fields[0].type == RS_TY_SLICE ||
                        (lower_box_pointee(l, v.type, &bpt) &&
                         (bpt.kind == RS_TY_SLICE || bpt.kind == RS_TY_DYN)))
                        return fetch(l, t, v.w, 0);
                    Wire ptr = load(scalar(RS_TY_PTR), v.w, 0);
                    return fetch(l, t, ptr, 0);
                }
            }
            /* Dereferencing a fat pointer (to a slice or dyn) yields

             * the fat pair itself, not a pair stored at the pointee. */

            if (is_fat_ptr(v.type)) return (Value){t, v.w, v.hi};

            /* Deref of String/Vec to a slice value: build the pair. */

            bool deref_slice9 = false;


            if (v.type.kind == RS_TY_STRUCT && v.type.id >= 0 &&

                (size_t)v.type.id < l->mod->struct_count &&

                (lower_container_name_starts(l->mod->structs[v.type.id].name,

                                           l->mod->structs[v.type.id].name_len, "String") ||

                 lower_container_name_starts(l->mod->structs[v.type.id].name,

                                           l->mod->structs[v.type.id].name_len, "Vec")))

                deref_slice9 = true;


            else if (v.type.kind == RS_TY_PTR && v.type.id >= 0 &&

                     (size_t)v.type.id < l->mod->ptr_count &&

                     l->mod->ptrs[v.type.id].elem_type == RS_TY_STRUCT &&

                     l->mod->ptrs[v.type.id].elem_struct_id >= 0 &&

                     (size_t)l->mod->ptrs[v.type.id].elem_struct_id <

                         l->mod->struct_count &&

                     (lower_container_name_starts(

                          l->mod->structs[l->mod->ptrs[v.type.id].elem_struct_id].name,

                          l->mod->structs[l->mod->ptrs[v.type.id].elem_struct_id].name_len, "String") ||

                      lower_container_name_starts(

                          l->mod->structs[l->mod->ptrs[v.type.id].elem_struct_id].name,

                          l->mod->structs[l->mod->ptrs[v.type.id].elem_struct_id].name_len, "Vec")))

                deref_slice9 = true;


            if (deref_slice9 &&

                (t.kind == RS_TY_SLICE || is_fat_ptr(t) || t.kind == RS_TY_PTR)) {

                Wire data9, len9;


                str_ptr_len(l, e, v, &data9, &len9);

                return (Value){t, data9, len9};

            }



            if (v.type.kind != RS_TY_PTR) {
                if (v.type.kind == t.kind &&
                    (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN ||
                     t.kind == RS_TY_ARRAY))
                    v.type = t;
                return v;
            }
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
        if (t.kind == RS_TY_BOOL)
            /* Normalize first: an 8-bit bool load LNOTs to ...FE,
             * which a branch would read as true. */
            return value(t, op1(OP_LNOT, cmp(CC_NE, v.w, num(0))));
        return value(t, narrow(t, op1(neg ? OP_NEG : OP_BITNOT, v.w)));
    }
    case RS_EXPR_BINARY: {
        RsBinaryOp op = e->u.binary.op;
        Value a = expression(l, e->u.binary.lhs);

        if (op == RS_BIN_AND || op == RS_BIN_OR) {
            Binding result = temporary(l, t);
            unsigned done = label();
            set(l, result, convert(l, t, a));
            branch(op == RS_BIN_AND ? OP_BRZ : OP_BRNZ, get(l, result).w, done);
            set(l, result, typed_expr(l, e->u.binary.rhs, t));
            mark(done);
            return get(l, result);
        }
        Value b = expression(l, e->u.binary.rhs);
        if ((op == RS_BIN_EQ || op == RS_BIN_NEQ) &&
            (e->u.binary.lhs->kind == RS_EXPR_STR ||
             e->u.binary.lhs->kind == RS_EXPR_BSTR ||
             e->u.binary.rhs->kind == RS_EXPR_STR ||
             e->u.binary.rhs->kind == RS_EXPR_BSTR)) {
            bool lhs_lit = e->u.binary.lhs->kind == RS_EXPR_STR ||
                           e->u.binary.lhs->kind == RS_EXPR_BSTR;
            Value subj = lhs_lit ? b : a;
            Value lit = lhs_lit ? a : b;
            Wire eq = slice_value_eq_literal(l, subj, lit);
            if (op == RS_BIN_NEQ) eq = op1(OP_LNOT, eq);
            return value(scalar(RS_TY_BOOL), eq);
        }
        /* `&x == &y` compares the pointees (PartialEq for &T), not the
         * addresses; raw-pointer comparisons do not involve a borrow. */
        {
            bool lhs_pointee = e->u.binary.lhs->kind == RS_EXPR_BORROW ||
                               expr_is_box_new(e->u.binary.lhs) ||
                               e->u.binary.lhs->kind == RS_EXPR_VAR;
            bool rhs_pointee = e->u.binary.rhs->kind == RS_EXPR_BORROW ||
                               expr_is_box_new(e->u.binary.rhs) ||
                               e->u.binary.rhs->kind == RS_EXPR_VAR;
            if ((op == RS_BIN_EQ || op == RS_BIN_NEQ) &&
                a.type.kind == RS_TY_PTR && b.type.kind == RS_TY_PTR &&
                a.type.id >= 0 && a.type.id == b.type.id &&
                (size_t)a.type.id < l->mod->ptr_count &&
                ((element(l, a.type).kind == RS_TY_STRUCT ||
                  element(l, a.type).kind == RS_TY_ENUM) ||
                 (e->u.binary.lhs->kind == RS_EXPR_BORROW &&
                  e->u.binary.rhs->kind == RS_EXPR_BORROW)) &&
                lhs_pointee && rhs_pointee) {
            Type pt = element(l, a.type);
            Value pa = a, pb = b;
            for (int depth = 0; pt.kind == RS_TY_PTR && pt.id >= 0 && depth < 4;
                 depth++) {
                pa = fetch(l, pt, pa.w, 0);
                pb = fetch(l, pt, pb.w, 0);
                pt = element(l, pt);
            }
            if (!rs_type_is_unresolved(pt.kind) && pt.kind != RS_TY_VOID) {
                pa = fetch(l, pt, pa.w, 0);
                pb = fetch(l, pt, pb.w, 0);
                Wire eq = equal_values(l, pa, pb, pt);
                if (op == RS_BIN_NEQ) eq = op1(OP_LNOT, eq);
                return value(scalar(RS_TY_BOOL), eq);
            }
            }
        }
        /* Box<T> equality compares pointees, not allocation addresses. */
        if ((op == RS_BIN_EQ || op == RS_BIN_NEQ) &&
            a.type.kind == RS_TY_STRUCT && a.type.id == b.type.id &&
            a.type.id >= 0 &&
            (size_t)a.type.id < l->mod->struct_count &&
            lower_container_name_starts(l->mod->structs[a.type.id].name,
                                        l->mod->structs[a.type.id].name_len, "Box")) {
            const RsStructDef *bsd = &l->mod->structs[a.type.id];
            if (bsd->is_instance && bsd->template_arg_count >= 1) {
                Type pt = type(bsd->template_args[0], bsd->template_arg_sids[0]);
                if (!rs_type_is_unresolved(pt.kind)) {
                    Wire ha = load(scalar(RS_TY_PTR), a.w, 0);
                    Wire hb = load(scalar(RS_TY_PTR), b.w, 0);
                    Value pa = fetch(l, pt, ha, 0);
                    Value pb = fetch(l, pt, hb, 0);
                    Wire eq = equal_values(l, pa, pb, pt);
                    if (op == RS_BIN_NEQ) eq = op1(OP_LNOT, eq);
                    return value(scalar(RS_TY_BOOL), eq);
                }
            }
        }
        return binary(l, op, a, b);
    }
    case RS_EXPR_CAST: {
        if (t.kind >= RS_TY_BOOL && t.kind <= RS_TY_USIZE &&
            e->u.cast.expr->type == RS_TY_ENUM &&
            e->u.cast.expr->struct_id >= 0 &&
            (size_t)e->u.cast.expr->struct_id < l->mod->enum_count) {
            const RsEnumDef *ed = &l->mod->enums[e->u.cast.expr->struct_id];
            if (!ed->has_any_payload) {
                Value v = expression(l, e->u.cast.expr);
                Wire tg = tag(l, v);
                Wire out = num(0);
                for (size_t i = ed->variant_count; i-- > 0;)
                    out = mux(cmp(CC_EQ, tg, num((int64_t)i)),
                              num(ed->variants[i].discr), out);
                return convert(l, t, value(scalar(RS_TY_I64), out));
            }
        }
        if (e->u.cast.transmute) {
            /* Transmuting a reference parameter to another reference or
             * an integer reinterprets its address, before autoderef. */
            if (e->u.cast.expr->kind == RS_EXPR_VAR &&
                ((t.kind >= RS_TY_BOOL && t.kind <= RS_TY_U128) ||
                 t.kind == RS_TY_PTR) &&
                !record(l, t)) {
                int li9 = find_local_binding(l, e->u.cast.expr->u.var.name,
                                             e->u.cast.expr->u.var.len);
                if (li9 >= 0 && (unsigned)li9 < l->count) {
                    Binding *bp9 = &l->locals[li9];
                    /* By-ref params (scalar or record) store the
                     * pointee frame address in value.w. */
                    bool refparam9 = false;
                    if (l->fn)
                        for (size_t pi9 = 0; pi9 < l->fn->param_count; pi9++)
                            if (l->fn->params[pi9].is_ref &&
                                rs_slice_eq(l->fn->params[pi9].name, l->fn->params[pi9].name_len, e->u.cast.expr->u.var.name, e->u.cast.expr->u.var.len))
                                refparam9 = true;
                    if (refparam9 || (t.kind != RS_TY_PTR &&
                        (bp9->memory || bp9->value.type.kind == RS_TY_PTR)))
                        return value(t, bp9->value.w);
                }
            }
            /* Evaluate at the checker's source type so reference
             * sources keep their pointer representation. */
            Value v = typed_expr(l, e->u.cast.expr,
                                 expr_type(e->u.cast.expr));
            /* Destination array length lost (context-typed transmute):

             * copy the source size; the caller's binding type carries

             * the real length. */

            if (record(l, t) && layout(l, t).size == 0 && record(l, v.type) &&

                layout(l, v.type).size > 0) {

                unsigned sz = layout(l, v.type).size;

                Wire dest = stack_bytes(l, sz, 8);


                copy_bytes(dest, v.w, sz);

                return value(t, dest);

            }


            if (record(l, t) && layout(l, t).size == 0)
                return default_value(l, t);
            if (t.kind == RS_TY_SLICE && v.type.kind == RS_TY_SLICE)
                return (Value){t, v.w, v.hi};
            if (t.kind == RS_TY_PTR && v.type.kind == RS_TY_PTR)
                return value(t, v.w);
            if (record(l, t) && record(l, v.type)) {
                unsigned sz = layout(l, t).size;
                if (sz == layout(l, v.type).size) {
                    Wire dest = frame(l, t);
                    copy_bytes(dest, v.w, sz);
                    return value(t, dest);
                }
            }
            if (!record(l, t) && record(l, v.type) && !pair(t)) {
                /* Aggregate source to scalar target: reinterpret
                 * the first word(s) of the frame. */
                return value(t, load(part(t, 0), v.w, 0));
            }
            if (record(l, t) && !record(l, v.type) && !pair(v.type)) {
                /* Scalar source to aggregate target: zero-fill the
                 * frame and store the scalar at offset 0. */
                Wire dest = frame(l, t);
                unsigned sz = layout(l, t).size;
                copy_bytes(dest, WIRE_NONE, sz);
                store(v.type, dest, 0, v.w);
                return value(t, dest);
            }
            if (v.type.kind == RS_TY_PTR && !record(l, t) && !pair(t) &&
                t.kind >= RS_TY_BOOL && t.kind <= RS_TY_U128)
                /* Pointer-to-int transmute reinterprets the address
                 * word (convert() would dereference the pointee). */
                return value(t, v.w);
            if (t.kind == RS_TY_PTR && !record(l, v.type) && !pair(v.type) &&
                v.type.kind >= RS_TY_BOOL && v.type.kind <= RS_TY_U128)
                return value(t, v.w);
            if (!record(l, t) && !record(l, v.type) && !pair(t) && !pair(v.type))
                return convert(l, t, v);
        }
        return typed_expr(l, e->u.cast.expr, t);
    }
    case RS_EXPR_CALL:
        if (!e->u.call.callee_expr &&
            (RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_ptr_eq") ||
             RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_ptr_ne")) &&
            e->u.call.args.count == 2) {
            Wire aw = WIRE_NONE, bw = WIRE_NONE;
            for (int pi = 0; pi < 2; pi++) {
                const RsExpr *a = e->u.call.args.items[pi];
                Type et = expr_type(a);
                Wire w;
                if (et.kind == RS_TY_PTR || et.kind == RS_TY_SLICE ||
                    et.kind == RS_TY_DYN) {
                    w = expression(l, a).w;
                } else {
                    RsExpr inner = *a;
                    RsExpr br;
                    memset(&br, 0, sizeof(br));
                    br.kind = RS_EXPR_BORROW;
                    br.span = a->span;
                    br.type = RS_TY_PTR;
                    br.struct_id = -1;
                    br.u.borrow.expr = &inner;
                    w = expression(l, &br).w;
                }
                if (pi == 0) aw = w; else bw = w;
            }
            Wire eq = cmp(CC_EQ, aw, bw);
            if (RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_ptr_ne"))
                eq = op1(OP_LNOT, eq);
            return value(scalar(RS_TY_BOOL), eq);
        }
        if (!e->u.call.callee_expr && !e->callee && find_fn_idx(l->mod, e) < 0 &&
            RS_STR_SUFFIX(e->u.call.name, e->u.call.name_len, "exit") &&
            e->u.call.args.count == 1) {
            Wire code9 = convert(l, scalar(RS_TY_I32),
                                 expression(l, e->u.call.args.items[0])).w;
            (void)call(l, true, runtime("exit", false), scalar(RS_TY_VOID), &code9, 1);
            return unit();
        }
        if (e->u.call.callee_expr && e->u.call.callee_expr->kind == RS_EXPR_PATH &&
            RS_STR_EQ(e->u.call.callee_expr->u.path.member, e->u.call.callee_expr->u.path.member_len, "exit") &&
            e->u.call.callee_expr->u.path.type_name &&
            e->u.call.callee_expr->u.path.type_len >= 7 &&
            memmem(e->u.call.callee_expr->u.path.type_name,
                   e->u.call.callee_expr->u.path.type_len, "process", 7)) {
            Wire code9 = e->u.call.args.count >= 1
                ? convert(l, scalar(RS_TY_I32), expression(l, e->u.call.args.items[0])).w
                : num(0);
            (void)call(l, true, runtime("exit", false), scalar(RS_TY_VOID), &code9, 1);
            return unit();
        }
        if (!e->u.call.callee_expr && !e->callee && find_fn_idx(l->mod, e) < 0 &&
            ((RS_STR_SUFFIX(e->u.call.name, e->u.call.name_len, "channel")) ||
             (RS_STR_SUFFIX(e->u.call.name, e->u.call.name_len, "sync_channel"))) &&
            t.kind == RS_TY_TUPLE && t.id >= 0 &&
            (size_t)t.id < l->mod->tuple_count) {
            const RsTupleDef *td = &l->mod->tuples[t.id];
            Type sender_t = tuple_elem_type(td, 0);
            Type receiver_t = td->count > 1 ? tuple_elem_type(td, 1) : sender_t;
            Type et = scalar(RS_TY_I64);
            if (sender_t.kind == RS_TY_STRUCT && sender_t.id >= 0 &&
                (size_t)sender_t.id < l->mod->struct_count) {
                const RsStructDef *sd = &l->mod->structs[sender_t.id];
                if (sd->is_instance && sd->template_arg_count >= 1 &&
                    !rs_type_is_unresolved(sd->template_args[0]))
                    et = type(sd->template_args[0], sd->template_arg_sids[0]);
            }
            if (e->explicit_type_count > 0 && !rs_type_is_unresolved(e->explicit_types[0]))
                et = type(e->explicit_types[0], e->explicit_sids[0]);
            Wire cellsz = num(16);
            Wire cell = call(l, true, runtime_alloc_fn("malloc", 1, true),
                             scalar(RS_TY_PTR), &cellsz, 1);
            /* Queue cell: [0] buffer handle, [8] element size once the
             * first send initializes the buffer at the real element type. */
            store(scalar(RS_TY_PTR), cell, 0, num(0));
            store(scalar(RS_TY_I64), cell, 8, num(0));
            (void)et;
            Layout tl = layout(l, t);
            Wire dest = frame(l, t);
            Wire sf = frame(l, sender_t);
            store(scalar(RS_TY_PTR), sf, 0, cell);
            put(l, dest, (int)tl.offsets[0], value(sender_t, sf));
            Wire rf = frame(l, receiver_t);
            store(scalar(RS_TY_PTR), rf, 0, cell);
            if (td->count > 1)
                put(l, dest, (int)tl.offsets[1], value(receiver_t, rf));
            return value(t, dest);
        }
        if (!e->u.call.callee_expr &&
            (RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_str_from_utf8_unchecked") ||
             RS_STR_EQ(e->u.call.name, e->u.call.name_len, "from_utf8_unchecked") ||
             RS_STR_EQ(e->u.call.name, e->u.call.name_len, "from_utf8_unchecked_mut")) &&
            e->u.call.args.count == 1) {
            /* Unchecked: the bytes are already a valid &str slice. */
            return typed_expr(l, e->u.call.args.items[0], t);
        }
        if (!e->u.call.callee_expr && RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_str_from_utf8") &&
            e->u.call.args.count == 1) {
            Value av = expression(l, e->u.call.args.items[0]);
            Wire d = WIRE_NONE, n = WIRE_NONE;
            str_ptr_len(l, e->u.call.args.items[0], av, &d, &n);
            return lower_result_from_utf8(l, expr_type(e), d, n, av);
        }
        if (!e->u.call.callee_expr &&
            lower_is_simd_intrinsic(e->u.call.name, e->u.call.name_len))
            return lower_simd_intrinsic(l, e);
        if (e->u.call.callee_expr)
            return lower_indirect_call(l, e, t);
        if (!e->callee && e->u.call.args.count == 1 &&
            ((RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_repeat")) ||
             (RS_STR_EQ(e->u.call.name, e->u.call.name_len, "repeat"))))
            return iter_repeat(l, e, t);
        if (!e->callee && RS_STR_EQ(e->u.call.name, e->u.call.name_len, "successors") && e->u.call.args.count == 2)
            return iter_successors(l, e, t);
        if (!e->callee && RS_STR_EQ(e->u.call.name, e->u.call.name_len, "empty") && e->u.call.args.count == 0)
            return iter_empty(l, e);
        if (!e->callee && RS_STR_EQ(e->u.call.name, e->u.call.name_len, "once") && e->u.call.args.count == 1)
            return iter_once(l, e);
        if (!e->callee &&
            ((RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_from_fn") ||
              RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_repeat_with")) &&
             e->u.call.args.count == 1))
            return iter_from_fn(l, e, t);
        if (!e->callee && RS_STR_EQ(e->u.call.name, e->u.call.name_len, "poll_fn") &&
            e->u.call.args.count == 1)
            return poll_fn_eager(l, e, t);
        if (!e->callee &&
            ((RS_STR_EQ(e->u.call.name, e->u.call.name_len, "unreachable")) ||
             (RS_STR_EQ(e->u.call.name, e->u.call.name_len, "unreachable_unchecked")))) {
            /* The panic message arguments are not evaluated; the path is
             * statically unreachable and only needs a well-typed value. */
            fail(l, e->span.line);
            if (t.kind == RS_TY_VOID) return unit();
            if (record(l, t) || (t.kind == RS_TY_ENUM && t.id >= 0)) {
                Wire d = frame(l, t);
                copy_bytes(d, WIRE_NONE, layout(l, t).size);
                return value(t, d);
            }
            return (Value){t, num(0), pair(t) ? num(0) : WIRE_NONE};
        }
        if (!e->callee && !e->u.call.callee_expr &&
            RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_fs_write") &&
            e->u.call.args.count == 2) {
            Value pv = expression(l, e->u.call.args.items[0]);
            Wire pd = WIRE_NONE, pl = num(0);
            str_ptr_len(l, e->u.call.args.items[0], pv, &pd, &pl);
            Value cv = expression(l, e->u.call.args.items[1]);
            Wire cd = WIRE_NONE, cl = num(0);
            str_ptr_len(l, e->u.call.args.items[1], cv, &cd, &cl);
            Type p[4] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                          scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
            Wire a[4] = { pd, pl, cd, cl };
            Wire rc = call(l, true,
                           runtime_cfrt_fn(l, "cf_rust_fs_write",
                                           scalar(RS_TY_I32), p, 4),
                           scalar(RS_TY_I32), a, 4);
            return lower_fs_status_result(l, expr_type(e), rc);
        }
        if (!e->callee && !e->u.call.callee_expr &&
            RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_fs_remove") &&
            e->u.call.args.count == 1) {
            Value pv = expression(l, e->u.call.args.items[0]);
            Wire pd = WIRE_NONE, pl = num(0);
            str_ptr_len(l, e->u.call.args.items[0], pv, &pd, &pl);
            Type p[2] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
            Wire a[2] = { pd, pl };
            Wire rc = call(l, true,
                           runtime_cfrt_fn(l, "cf_rust_fs_remove",
                                           scalar(RS_TY_I32), p, 2),
                           scalar(RS_TY_I32), a, 2);
            return lower_fs_status_result(l, expr_type(e), rc);
        }
        if (!e->callee && !e->u.call.callee_expr &&
            (RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_fs_metadata") ||
             RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_fs_symlink_metadata")) &&
            e->u.call.args.count == 1) {
            Value pv = expression(l, e->u.call.args.items[0]);
            Wire pd = WIRE_NONE, pl = num(0);
            str_ptr_len(l, e->u.call.args.items[0], pv, &pd, &pl);
            bool follow = RS_STR_EQ(e->u.call.name, e->u.call.name_len,
                                    "__cf_fs_metadata");
            return lower_fs_metadata_result(l, expr_type(e), pd, pl, follow);
        }
        if (!e->callee && !e->u.call.callee_expr &&
            RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_fs_read_dir") &&
            e->u.call.args.count == 1) {
            Value pv = expression(l, e->u.call.args.items[0]);
            Wire pd = WIRE_NONE, pl = num(0);
            str_ptr_len(l, e->u.call.args.items[0], pv, &pd, &pl);
            return lower_fs_readdir_result(l, expr_type(e), pd, pl);
        }
        if (!e->callee && !e->u.call.callee_expr &&
            RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_fs_canonicalize") &&
            e->u.call.args.count == 1) {
            Value pv = expression(l, e->u.call.args.items[0]);
            Wire pd = WIRE_NONE, pl = num(0);
            str_ptr_len(l, e->u.call.args.items[0], pv, &pd, &pl);
            return lower_fs_canonicalize_result(l, expr_type(e), pd, pl);
        }
        if (!e->callee && !e->u.call.callee_expr &&
            RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_fs_read") &&
            e->u.call.args.count == 1) {
            Value pv = expression(l, e->u.call.args.items[0]);
            Wire pd = WIRE_NONE, pl = num(0);
            str_ptr_len(l, e->u.call.args.items[0], pv, &pd, &pl);
            Wire outp = call(l, true, runtime_alloc_fn("malloc", 1, true),
                             scalar(RS_TY_PTR), &(Wire){num(8)}, 1);
            Wire outl = call(l, true, runtime_alloc_fn("malloc", 1, true),
                             scalar(RS_TY_PTR), &(Wire){num(8)}, 1);
            store(scalar(RS_TY_PTR), outp, 0, num(0));
            store(scalar(RS_TY_U64), outl, 0, num(0));
            Type p[4] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                          scalar(RS_TY_PTR), scalar(RS_TY_PTR) };
            Wire a[4] = { pd, pl, outp, outl };
            Wire rc = call(l, true,
                           runtime_cfrt_fn(l, "cf_rust_fs_read_file",
                                           scalar(RS_TY_I32), p, 4),
                           scalar(RS_TY_I32), a, 4);
            Type rt = expr_type(e);
            const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                                    (size_t)rt.id < l->mod->enum_count)
                                       ? &l->mod->enums[rt.id] : NULL;
            Wire dest = frame(l, rt);
            copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
            if (!red) return value(rt, dest);
            int okv = rs_find_enum_variant(red, "Ok", 2);
            int errv = rs_find_enum_variant(red, "Err", 3);
            if (okv < 0) okv = 0;
            if (errv < 0) errv = 1;
            unsigned err = label(), done = label();
            branch(OP_BRNZ, rc, err);
            tag_store(l, dest, rt, num(okv));
            {
                Type pt = variant_type(&red->variants[okv]);
                Wire fp = load(scalar(RS_TY_PTR), outp, 0);
                Wire fl = load(scalar(RS_TY_U64), outl, 0);
                Type st = expr_type(e->u.call.args.items[0]);
                (void)st;
                int ssl = rs_intern_slice(l->mod, RS_TY_U8, -1, false);
                Value bv = { type(RS_TY_SLICE, ssl), fp, fl };
                Value vv = vec_from_value(l, pt, scalar(RS_TY_U8), bv);
                put(l, dest, (int)layout(l, rt).offsets[0], vv);
            }
            jump(done);
            mark(err);
            tag_store(l, dest, rt, num(errv));
            mark(done);
            return value(rt, dest);
        }
        {
            /* Calling a capture-moving closure (FnOnce) consumes the
             * captures: they were moved into the body (and drop there
             * via the capture params), so the host locals they were
             * forwarded from must not drop them again. */
            if (e->callee && e->callee->closure_moves_capture) {
                size_t cap09 =
                    e->callee->param_count >= e->callee->closure_cap_count
                        ? e->callee->param_count -
                              e->callee->closure_cap_count
                        : 0;
                for (size_t pi9 = cap09; pi9 < e->callee->param_count; pi9++) {
                    const RsParam *cp9 = &e->callee->params[pi9];
                    if (cp9->is_ref || cp9->name_len == 0) continue;
                    int li9 = find_local_binding(l, cp9->name, cp9->name_len);
                    if (li9 >= 0 && (unsigned)li9 < l->count)
                        live_clear_binding(l, l->locals[li9]);
                }
            }
            Value cv = e->callee ? invoke(l, e->callee, NULL, &e->u.call.args)
                                 : fixed_point(l, e);
            if (e->callee && cv.type.kind == RS_TY_PTR &&
                t.kind != RS_TY_PTR && !rs_type_is_unresolved(t.kind))
                return fetch(l, t, cv.w, 0);
            if ((cv.type.kind != t.kind || cv.type.id != t.id) &&
                !rs_type_is_unresolved(t.kind) &&
                !rs_type_is_unresolved(cv.type.kind))
                return convert(l, t, cv);
            return cv;
        }
    case RS_EXPR_PRINTLN: return print_expr(l, e);
    case RS_EXPR_IF: return conditional(l, e, t);
    case RS_EXPR_STRUCT_LIT: {
        Wire dest = frame(l, t);
        Value hv0 = value(scalar(RS_TY_PTR), num(0));
        bool have0 = false, have1 = false;
        Wire have0_len = WIRE_NONE;
        bool string_lit = t.kind == RS_TY_STRUCT && t.id >= 0 &&
            (size_t)t.id < l->mod->struct_count &&
            l->mod->structs[t.id].field_count >= 2 &&
            lower_struct_is_string_like(&l->mod->structs[t.id]);
        if (e->u.struct_lit.field_count < l->mod->structs[t.id].field_count)
            copy_bytes(dest, WIRE_NONE, layout(l, t).size);
        /* Struct update (`..base`): the parser expands missing
         * fields to FIELD accesses on the shared base expr.
         * Evaluate a temporary base once, fetch missing fields
         * from it, and drop its overridden fields (issue-17302). */
        struct UpdBase9 { const RsExpr *expr; Value v; } ub9[4];
        unsigned nub9 = 0;
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            const RsFieldInit *f = &e->u.struct_lit.fields[i];
            if (f->value->kind != RS_EXPR_FIELD || !f->value->u.field.base)
                continue;
            const RsExpr *be = f->value->u.field.base;
            if (be->kind != RS_EXPR_STRUCT_LIT && be->kind != RS_EXPR_CALL &&
                be->kind != RS_EXPR_METHOD_CALL)
                continue;
            bool seen9 = false;
            for (unsigned u9 = 0; u9 < nub9; u9++)
                if (ub9[u9].expr == be) seen9 = true;
            if (!seen9 && nub9 < 4) {
                ub9[nub9].expr = be;
                ub9[nub9].v.w = WIRE_NONE;
                nub9++;
            }
        }
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            const RsFieldInit *f = &e->u.struct_lit.fields[i];
            Type ft = field_type(&l->mod->structs[t.id].fields[f->index]);
            unsigned off = layout(l, t).offsets[f->index];
            Value fv9;
            int ubi9 = -1;
            if (f->value->kind == RS_EXPR_FIELD && f->value->u.field.base) {
                for (unsigned u9 = 0; u9 < nub9; u9++)
                    if (ub9[u9].expr == f->value->u.field.base) ubi9 = (int)u9;
            }
            if (ubi9 >= 0) {
                /* Evaluate the base lazily, at the first field taken
                 * from it: explicit fields (and their side effects)
                 * run first, matching source evaluation order. */
                if (ub9[ubi9].v.w == WIRE_NONE)
                    ub9[ubi9].v = expression(l, ub9[ubi9].expr);
                fv9 = fetch(l, ft, ub9[ubi9].v.w, (int)off);
            } else if (string_lit && f->index == 0) {
                /* String::from(arg) stores the data pointer in field 0; the
                 * source length must be captured before converting to the
                 * thin handle pointer, otherwise embedded NULs are lost to
                 * strlen. */
                Value raw = expression(l, f->value);
                Wire d = WIRE_NONE, l9 = WIRE_NONE;
                str_ptr_len(l, f->value, raw, &d, &l9);
                fv9 = convert(l, ft, raw);
                have0_len = l9;
            } else
                fv9 = typed_expr(l, f->value, ft);
            put(l, dest, off, fv9);
            if (f->index == 0) { hv0 = fv9; have0 = true; }
            if (f->index == 1) have1 = true;
        }
        for (unsigned u9 = 0; u9 < nub9; u9++) {
            /* A fully-overridden base still evaluates for side effects. */
            if (ub9[u9].v.w == WIRE_NONE)
                ub9[u9].v = expression(l, ub9[u9].expr);
            const RsStructDef *bsd9 = &l->mod->structs[t.id];
            for (size_t fi9 = 0; fi9 < bsd9->field_count; fi9++) {
                bool from_base9 = false;
                for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
                    const RsFieldInit *f = &e->u.struct_lit.fields[i];
                    if (f->index == fi9 && f->value->kind == RS_EXPR_FIELD &&
                        f->value->u.field.base == ub9[u9].expr)
                        from_base9 = true;
                }
                if (!from_base9)
                    drop_value_at(l, field_type(&bsd9->fields[fi9]),
                                  offset(ub9[u9].v.w,
                                         (unsigned)layout(l, t).offsets[fi9]));
            }
            /* Taken fields were copied into dest and overridden
             * fields dropped above: the base temporary is consumed. */
            temp_unregister(l, ub9[u9].v.w);
        }
        if (!have0 && t.kind == RS_TY_STRUCT && t.id >= 0 &&
            (size_t)t.id < l->mod->struct_count &&
            l->mod->structs[t.id].field_count >= 1 &&
            lower_struct_is_string_like(&l->mod->structs[t.id])) {
            /* Field-less String literal: non-null "" handle. */
            store(scalar(RS_TY_PTR), dest,
                  (int)layout(l, t).offsets[0], literal("", 1));
        }
        if (have0 && !have1 && t.kind == RS_TY_STRUCT && t.id >= 0 &&
            (size_t)t.id < l->mod->struct_count &&
            l->mod->structs[t.id].field_count >= 2 &&
            lower_struct_is_string_like(&l->mod->structs[t.id])) {
            /* Checker-synthesized String::from struct lits carry only
             * the handle field; derive the length from the handle value
             * (stored len for String args, fat hi for slices, strlen
             * for thin C-string pointers). */
            Wire slen9;
            if (have0_len != WIRE_NONE)
                slen9 = have0_len;
            else if (hv0.type.kind == RS_TY_STRUCT && hv0.type.id >= 0 &&
                (size_t)hv0.type.id < l->mod->struct_count &&
                lower_container_name_starts(l->mod->structs[hv0.type.id].name,
                                            l->mod->structs[hv0.type.id].name_len, "String"))
                slen9 = load(scalar(RS_TY_USIZE), hv0.w, 8);
            else if (hv0.hi != WIRE_NONE)
                slen9 = hv0.hi;
            else {
                Wire one9[1] = { hv0.w };
                slen9 = call(l, true, runtime_strlen(), scalar(RS_TY_USIZE), one9, 1);
            }
            store(scalar(RS_TY_USIZE), dest, (int)layout(l, t).offsets[1], slen9);
        }
        temp_register(l, dest, t);
        return value(t, dest);
    }
    case RS_EXPR_FIELD: {
        Value base = expression(l, e->u.field.base);
        Type bt = base.type;
        char ltf_name[256], ltf_recv[256], ltf_det[384];
        size_t ltf_n = e->u.field.name_len < sizeof(ltf_name) - 1
                           ? e->u.field.name_len : sizeof(ltf_name) - 1;
        memcpy(ltf_name, e->u.field.name, ltf_n);
        ltf_name[ltf_n] = '\0';
        lower_trace_type_desc(l->mod, bt, ltf_recv, sizeof(ltf_recv));
        bool ltf = cf_driver_trace_resolution_enabled(ltf_name, ltf_recv, NULL);
        if (ltf)
            cf_driver_trace_resolution("rust", "field", "lower", ltf_name,
                                       ltf_recv, "start", "");
        for (int depth = 0; depth < 12; depth++) {
            if (bt.kind == RS_TY_PTR && bt.id >= 0 &&
                (size_t)bt.id < l->mod->ptr_count) {
                const RsPtrDef *pd = &l->mod->ptrs[bt.id];
                if (pd->elem_type == RS_TY_STRUCT || pd->elem_type == RS_TY_ENUM) {
                    bt = type(pd->elem_type, pd->elem_struct_id);
                    continue;
                }
                if (pd->elem_type == RS_TY_PTR) {
                    base.w = load(scalar(RS_TY_PTR), base.w, 0);
                    bt = type(RS_TY_PTR, pd->elem_struct_id);
                    continue;
                }
                break;
            }
            if (bt.kind != RS_TY_STRUCT || bt.id < 0 ||
                (size_t)bt.id >= l->mod->struct_count)
                break;
            const RsStructDef *bsd = &l->mod->structs[bt.id];
            bool has_field = false;
            for (size_t fz = 0; fz < bsd->field_count; fz++)
                if (rs_slice_eq(bsd->fields[fz].name, bsd->fields[fz].name_len,
                                e->u.field.name, e->u.field.name_len)) {
                    has_field = true;
                    break;
                }
            if (has_field) break;
            bool smart_ptr =
                RS_STR_PREFIX(bsd->name, bsd->name_len, "Box") ||
                RS_STR_PREFIX(bsd->name, bsd->name_len, "Arc") ||
                RS_STR_PREFIX(bsd->name, bsd->name_len, "Rc");
            int inner_sid = -1;
            RsTypeKind inner_ty = RS_TY_UNKNOWN;
            if (smart_ptr && bsd->is_instance &&
                bsd->template_arg_count >= 1 &&
                bsd->template_args[0] == RS_TY_STRUCT &&
                bsd->template_arg_sids[0] >= 0) {
                inner_ty = bsd->template_args[0];
                inner_sid = bsd->template_arg_sids[0];
            } else if (smart_ptr && bsd->field_count >= 1 &&
                       bsd->fields[0].elem_type == RS_TY_STRUCT &&
                       bsd->fields[0].elem_struct_id >= 0) {
                inner_ty = bsd->fields[0].elem_type;
                inner_sid = bsd->fields[0].elem_struct_id;
            }
            if (inner_sid >= 0 && (size_t)inner_sid < l->mod->struct_count) {
                Wire inner = load(scalar(RS_TY_PTR), base.w, 0);
                bt = type(inner_ty, inner_sid);
                base = value(bt, inner);
                if (ltf) {
                    char ib[200];
                    lower_trace_type_desc(l->mod, bt, ib, sizeof(ib));
                    snprintf(ltf_det, sizeof(ltf_det), "inner=%.180s", ib);
                    cf_driver_trace_resolution("rust", "field", "lower",
                                               ltf_name, ltf_recv,
                                               "unwrap-smartptr", ltf_det);
                }
                continue;
            }
            if (bsd->field_count == 1 &&
                bsd->fields[0].type == RS_TY_STRUCT &&
                bsd->fields[0].struct_id >= 0 &&
                RS_STR_EQ(bsd->fields[0].name, bsd->fields[0].name_len, "value")) {
                bt = type(bsd->fields[0].type, bsd->fields[0].struct_id);
                if (ltf) {
                    char ib[200];
                    lower_trace_type_desc(l->mod, bt, ib, sizeof(ib));
                    snprintf(ltf_det, sizeof(ltf_det), "field=value inner=%.180s", ib);
                    cf_driver_trace_resolution("rust", "field", "lower",
                                               ltf_name, ltf_recv,
                                               "unwrap-wrapper", ltf_det);
                }
                continue;
            }
            break;
        }
        if (!record(l, bt)) {
            if (ltf) {
                snprintf(ltf_det, sizeof(ltf_det), "reason=non-record receiver kind=%d id=%d",
                         (int)bt.kind, bt.id);
                cf_driver_trace_resolution("rust", "field", "lower", ltf_name,
                                           ltf_recv, "failure", ltf_det);
            }
            if (rs_type_is_unresolved(bt.kind) || bt.kind == RS_TY_VOID ||
                bt.kind == RS_TY_DYN ||
                (bt.kind == RS_TY_PTR && bt.id >= 0 &&
                 (size_t)bt.id < l->mod->ptr_count &&
                 rs_type_is_unresolved(l->mod->ptrs[bt.id].elem_type))) {
                RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
                return default_value(l, t);
            }
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "field access on non-record value (kind=%d id=%d field=%.*s fn=%s)",
                                   (int)bt.kind, bt.id, (int)e->u.field.name_len,
                                   e->u.field.name, s_cur_fn ? s_cur_fn : "-");
        }
        if (ltf) {
            char fb[200];
            lower_trace_type_desc(l->mod, bt, fb, sizeof(fb));
            snprintf(ltf_det, sizeof(ltf_det), "struct=%.180s struct_id=%d field_index=%u",
                     fb, bt.id, e->u.field.index);
            cf_driver_trace_resolution("rust", "field", "lower", ltf_name,
                                       ltf_recv, "success", ltf_det);
        }
        return fetch(l, t, base.w, layout(l, bt).offsets[e->u.field.index]);
    }
    case RS_EXPR_TUPLE_LIT:
    case RS_EXPR_ARRAY_LIT:
    case RS_EXPR_ARRAY_REPEAT:
        return typed_expr(l, e, t);
    case RS_EXPR_VEC_LIT:
        return vec_literal(l, e, t);
    case RS_EXPR_TUPLE_INDEX: {
        Value base = expression(l, e->u.tuple_index.base);
        Type bt = base.type;
        if (bt.kind == RS_TY_PTR && bt.id >= 0 && (size_t)bt.id < l->mod->ptr_count) {
            const RsPtrDef *pd = &l->mod->ptrs[bt.id];
            if (pd->elem_type == RS_TY_STRUCT || pd->elem_type == RS_TY_ENUM ||
                pd->elem_type == RS_TY_TUPLE)
                bt = type(pd->elem_type, pd->elem_struct_id);
        }
        if (!record(l, bt)) {
            if (e->u.tuple_index.index == 0 &&
                !rs_type_is_unresolved(bt.kind) && bt.kind != RS_TY_VOID)
                return convert(l, t, base);
            if (rs_type_is_unresolved(bt.kind) || bt.kind == RS_TY_VOID) {
                RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
                return default_value(l, t);
            }
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "tuple index on non-record value");
        }
        return fetch(l, t, base.w, layout(l, bt).offsets[e->u.tuple_index.index]);
    }
    case RS_EXPR_INDEX: {
        Value base = expression(l, e->u.index.base);
        if (base.type.kind == RS_TY_STRUCT && base.type.id >= 0 &&
            (size_t)base.type.id < l->mod->struct_count &&
            lower_container_name_starts(l->mod->structs[base.type.id].name,
                                        l->mod->structs[base.type.id].name_len,
                                        "HashMap") &&
            l->mod->structs[base.type.id].template_arg_count >= 2 &&
            !e->u.index.is_range) {
            const RsStructDef *msd = &l->mod->structs[base.type.id];
            Type kt = type(msd->template_args[0], msd->template_arg_sids[0]);
            kt.elem = msd->template_arg_elem_types[0];
            kt.elem_id = msd->template_arg_elem_sids[0];
            kt.len = msd->template_arg_array_lens[0];
            Type vt = type(msd->template_args[1], msd->template_arg_sids[1]);
            vt.elem = msd->template_arg_elem_types[1];
            vt.elem_id = msd->template_arg_elem_sids[1];
            vt.len = msd->template_arg_array_lens[1];
            lower_map_normalize_type(l, &kt);
            lower_map_normalize_type(l, &vt);
            Wire handle = load(scalar(RS_TY_PTR), base.w, 0);
            Wire kd = WIRE_NONE, kl = WIRE_NONE;
            lower_map_key_view(l, e->u.index.index, kt, &kd, &kl);
            Wire ga[3] = { handle, kd, kl };
            Wire got = vec_cfrt_call(l, "cf_map_get",
                                     scalar(RS_TY_PTR), ga, 3);
            Value dflt = default_value(l, vt);
            unsigned have = label(), done = label();
            Binding res = temporary(l, vt);
            set(l, res, dflt);
            branch(OP_BRZ, got, have);
            set(l, res, fetch(l, vt, got, 0));
            mark(have);
            mark(done);
            return get(l, res);
        }
        while (base.type.kind == RS_TY_PTR && base.type.id >= 0 &&
               (size_t)base.type.id < l->mod->ptr_count &&
               l->mod->ptrs[base.type.id].elem_type == RS_TY_PTR) {
            const RsPtrDef *ipd = &l->mod->ptrs[base.type.id];
            Wire nw = load(scalar(RS_TY_PTR), base.w, 0);
            base.type = type(ipd->elem_type, ipd->elem_struct_id);
            base.w = nw;
            base.hi = WIRE_NONE;
        }
        Value idxv;
        if (e->u.index.index) idxv = expression(l, e->u.index.index);
        else idxv = value(scalar(RS_TY_I64), num(0));
        Wire i = lower_index_wire(l, idxv);
        if (e->u.index.implicit_for && !e->u.index.is_range) {
            /* For-loop desugar indexes the iterator sequentially:
             * on a dyn Iterator receiver each index consumes one
             * next() item. */
            Value dynv9 = base;
            bool have_dyn9 = true;
            if (base.type.kind == RS_TY_STRUCT && base.type.id >= 0 &&
                (size_t)base.type.id < l->mod->struct_count &&
                l->mod->structs[base.type.id].field_count >= 1 &&
                l->mod->structs[base.type.id].fields[0].type == RS_TY_DYN &&
                l->mod->structs[base.type.id].fields[0].struct_id >= 0 &&
                (size_t)l->mod->structs[base.type.id].fields[0].struct_id <
                    l->mod->dyn_count) {
                dynv9 = fetch(l, type(RS_TY_DYN,
                                      l->mod->structs[base.type.id]
                                          .fields[0].struct_id), base.w, 0);
            } else if (base.type.kind == RS_TY_PTR && base.type.id >= 0 &&
                       (size_t)base.type.id < l->mod->ptr_count &&
                       l->mod->ptrs[base.type.id].elem_type == RS_TY_DYN &&
                       l->mod->ptrs[base.type.id].elem_struct_id >= 0 &&
                       (size_t)l->mod->ptrs[base.type.id].elem_struct_id <
                           l->mod->dyn_count) {
                dynv9 = (Value){type(RS_TY_DYN,
                                     l->mod->ptrs[base.type.id].elem_struct_id),
                                base.w,
                                base.hi != WIRE_NONE ? base.hi : num(0)};
            } else if (base.type.kind != RS_TY_DYN) {
                have_dyn9 = false;
            }
            if (have_dyn9 && dynv9.type.id >= 0 &&
                (size_t)dynv9.type.id < l->mod->dyn_count) {
                const RsDynDef *dd9 = &l->mod->dyns[dynv9.type.id];
                if (lower_trait_name_eq(dd9->trait_name, dd9->trait_len,
                                        "Iterator", 8)) {
                    Type ity9 = scalar(RS_TY_I64);
                    bool have_ity9 = false;
                    for (size_t ai9 = 0; ai9 < dd9->assoc_count; ai9++) {
                        if (RS_STR_EQ(dd9->assoc_names[ai9], dd9->assoc_lens[ai9],
                                      "Item")) {
                            ity9 = (Type){dd9->assoc_types[ai9],
                                          dd9->assoc_sids[ai9],
                                          dd9->assoc_elem_types[ai9],
                                          dd9->assoc_elem_sids[ai9],
                                          dd9->assoc_array_lens[ai9]};
                            have_ity9 = true;
                            break;
                        }
                    }
                    if (!have_ity9) {
                        for (size_t si9 = 0; si9 < l->mod->struct_count; si9++) {
                            const RsStructDef *sd9 = &l->mod->structs[si9];
                            if (sd9->name && sd9->iter_def > 0) {
                                const RsIterDef *rd9 =
                                    &l->mod->iters[sd9->iter_def - 1];
                                ity9 = type(rd9->item_type, rd9->item_sid);
                                break;
                            }
                        }
                    }
                    /* Frame cell: a flop-slot result would not join
                     * across the hash branches, and a malloc result
                     * wire is itself branch-fragile. */
                    Wire cell9 = frame(l, ity9);
                    copy_bytes(cell9, WIRE_NONE, layout(l, ity9).size);
                    unsigned end9 = label();
                    bool any9 = false;
                    for (size_t si9 = 0; si9 < l->mod->struct_count; si9++) {
                        const RsStructDef *sd9 = &l->mod->structs[si9];
                        if (!sd9->name || sd9->iter_def <= 0) continue;
                        const RsIterDef *rd9d = &l->mod->iters[sd9->iter_def - 1];
                        if (rd9d->item_type != ity9.kind ||
                            rd9d->item_sid != ity9.id)
                            continue;
                        any9 = true;
                        unsigned next9 = label();
                        branch(OP_BRNZ,
                               cmp(CC_NE, dynv9.hi,
                                   num(lower_type_hash(sd9->name,
                                                       sd9->name_len))), next9);
                        Value nxt9 = iter_next_option(l, sd9->iter_def - 1,
                                                      dynv9.w);
                        const RsEnumDef *ed9 =
                            &l->mod->enums[nxt9.type.id];
                        int some9 = rs_find_enum_variant(ed9, "Some", 4);
                        unsigned have9 = label();
                        branch(OP_BRNZ, cmp(CC_EQ, tag(l, nxt9), num(some9)), have9);
                        put(l, cell9, 0, default_value(l, ity9));
                        jump(end9);
                        mark(have9);
                        put(l, cell9, 0, convert(l, ity9, payload(l, nxt9, some9)));
                        jump(end9);
                        mark(next9);
                    }
                    if (any9) {
                        mark(end9);
                        Value out9 = fetch(l, ity9, cell9, 0);
                        return rs_type_is_unresolved(t.kind) ? out9
                             : convert(l, t, out9);
                    }
                }
            }
        }
        if (!e->u.index.is_range &&
            (base.type.kind == RS_TY_SLICE || base.type.kind == RS_TY_ARRAY) &&
            e->u.index.index && e->u.index.index->type == RS_TY_STRUCT &&
            e->u.index.index->struct_id >= 0 &&
            (size_t)e->u.index.index->struct_id < l->mod->struct_count) {
            const RsStructDef *ixsd =
                &l->mod->structs[e->u.index.index->struct_id];
            int soff = -1, eoff = -1;
            for (size_t fi = 0; fi < ixsd->field_count; fi++) {
                if (RS_STR_EQ(ixsd->fields[fi].name, ixsd->fields[fi].name_len, "start"))
                    soff = (int)layout(l, type(RS_TY_STRUCT,
                                               e->u.index.index->struct_id)).offsets[fi];
                if (RS_STR_EQ(ixsd->fields[fi].name, ixsd->fields[fi].name_len, "end"))
                    eoff = (int)layout(l, type(RS_TY_STRUCT,
                                               e->u.index.index->struct_id)).offsets[fi];
            }
            if (soff >= 0 && eoff >= 0) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                Wire start = load(scalar(RS_TY_USIZE), idxv.w, soff);
                Wire end = load(scalar(RS_TY_USIZE), idxv.w, eoff);
                Type el = element(l, base.type);
                Wire addr = indexed(l, base.w, el, start);
                return (Value){t, addr, op2(OP_SUB, end, start)};
            }
        }
        if (base.type.kind == RS_TY_PTR && base.type.id >= 0 &&
            (size_t)base.type.id < l->mod->ptr_count &&
            l->mod->ptrs[base.type.id].elem_type == RS_TY_STRUCT &&
            l->mod->ptrs[base.type.id].elem_struct_id >= 0 &&
            (size_t)l->mod->ptrs[base.type.id].elem_struct_id < l->mod->struct_count) {
            base.type = type(RS_TY_STRUCT, l->mod->ptrs[base.type.id].elem_struct_id);
        }
        if (base.type.kind == RS_TY_STRUCT && base.type.id >= 0 &&
            (size_t)base.type.id < l->mod->struct_count) {
            const RsStructDef *bsd = &l->mod->structs[base.type.id];
            bool wrapper =
                lower_container_name_starts(bsd->name, bsd->name_len, "Box") ||
                lower_container_name_starts(bsd->name, bsd->name_len, "Arc") ||
                lower_container_name_starts(bsd->name, bsd->name_len, "Rc") ||
                lower_container_name_starts(bsd->name, bsd->name_len, "RefCell") ||
                lower_container_name_starts(bsd->name, bsd->name_len, "Mutex");
            if (wrapper && bsd->template_arg_count >= 1) {
                RsTypeKind ity = bsd->template_args[0];
                if (ity == RS_TY_ARRAY && !e->u.index.is_range) {
                    Type et = type(bsd->template_arg_elem_types[0],
                                   bsd->template_arg_elem_sids[0]);
                    Wire ptr = load(scalar(RS_TY_PTR), base.w, 0);
                    return fetch(l, et, indexed(l, ptr, et, i), 0);
                } else if (ity == RS_TY_SLICE && !e->u.index.is_range) {
                    int ssid = bsd->template_arg_sids[0];
                    if (ssid >= 0 && (size_t)ssid < l->mod->slice_count) {
                        const RsSliceDef *sl = &l->mod->slices[ssid];
                        Type et = type(sl->elem_type, sl->elem_struct_id);
                        Wire ptr = load(scalar(RS_TY_PTR), base.w, 0);
                        return fetch(l, et, indexed(l, ptr, et, i), 0);
                    }
                }
            }
        }
        if (base.type.kind == RS_TY_STRUCT && base.type.id >= 0 &&
            (size_t)base.type.id < l->mod->struct_count &&
            lower_container_name_starts(l->mod->structs[base.type.id].name,
                                        l->mod->structs[base.type.id].name_len,
                                        "String")) {
            Wire ptr = load(scalar(RS_TY_PTR), base.w, 0);
            Wire slen = load(scalar(RS_TY_USIZE), base.w, 8);
            if (!e->u.index.is_range) {
                return fetch(l, scalar(RS_TY_U8), op2(OP_ADD, ptr, i), 0);
            }
            Wire hi = e->u.index.hi ? expression(l, e->u.index.hi).w : slen;
            Wire addr = op2(OP_ADD, ptr, i);
            return (Value){t, addr, op2(OP_SUB, hi, i)};
        }
        if (base.type.kind == RS_TY_STRUCT && base.type.id >= 0 &&
            (size_t)base.type.id < l->mod->struct_count) {
            const RsStructDef *vbsd = &l->mod->structs[base.type.id];
            bool vec_like =
                lower_container_name_starts(vbsd->name, vbsd->name_len, "Vec") ||
                lower_container_name_starts(vbsd->name, vbsd->name_len, "VecDeque");
            if (vec_like && vbsd->template_arg_count >= 1 &&
                (!rs_type_is_unresolved(vbsd->template_args[0]) ||
                 e->u.index.is_range)) {
                /* Range index on a placeholder-element Vec (vec![] with
                 * pushes): the length comes from the descriptor, which
                 * is element-kind independent. */
                Type et = type(vbsd->template_args[0], vbsd->template_arg_sids[0]);
                Wire vh = load(scalar(RS_TY_PTR), base.w, 0);
                Wire ptr = vec_data_of(l, vh);
                if (!e->u.index.is_range) {
                    Wire addr = indexed(l, ptr, et, i);
                    if (e->u.index.implicit_for && t.kind == RS_TY_PTR)
                        return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN || is_fat_ptr(t)) ? fetch(l, t, addr, 0) : value(t, addr);
                    return fetch(l, et, addr, 0);
                }
                Wire hi = e->u.index.hi ? expression(l, e->u.index.hi).w : vec_len_of(l, vh);
                Wire addr = indexed(l, ptr, et, i);
                return (Value){t, addr, op2(OP_SUB, hi, i)};
            }
        }
        if (e->u.index.implicit_for) {
            int iter_sid = -1;
            Wire iter_addr = base.w;
            if (base.type.kind == RS_TY_STRUCT && base.type.id >= 0 &&
                (size_t)base.type.id < l->mod->struct_count)
                iter_sid = base.type.id;
            else if (base.type.kind == RS_TY_PTR && base.type.id >= 0 &&
                     (size_t)base.type.id < l->mod->ptr_count &&
                     l->mod->ptrs[base.type.id].elem_type == RS_TY_STRUCT)
                iter_sid = l->mod->ptrs[base.type.id].elem_struct_id;
            if (iter_sid >= 0 && (size_t)iter_sid < l->mod->struct_count &&
                l->mod->structs[iter_sid].iter_def > 0) {
                int iid = l->mod->structs[iter_sid].iter_def - 1;
                if ((size_t)iid < l->mod->iter_count) {
                    const RsStructDef *msd = &l->mod->structs[iter_sid];
                    const RsIterDef *mdef = &l->mod->iters[iid];
                    if (mdef->kind == RS_ITER_MAP_ENTRIES &&
                        (lower_container_name_starts(msd->name, msd->name_len, "HashMap") ||
                         lower_container_name_starts(msd->name, msd->name_len, "BTreeMap"))) {
                        Wire handle = load(scalar(RS_TY_PTR), base.w, 0);
                        Value item = iter_map_entry_value(l, mdef, handle, i);
                        return (item.type.kind == t.kind && item.type.id == t.id)
                                   ? item : convert(l, t, item);
                    }
                    return iter_index_item(l, iid, iter_addr, i);
                }
            }
        }
        while (base.type.kind == RS_TY_PTR && base.type.id >= 0 &&
               (size_t)base.type.id < l->mod->ptr_count) {
            Type et0 = element(l, base.type);
            if (et0.kind != RS_TY_ARRAY && et0.kind != RS_TY_SLICE) break;
            base.type = et0;
        }
        Type el = element(l, base.type);
        if (rs_type_is_unresolved(el.kind)) {
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
            return default_value(l, t);
        }
        size_t base_arr_inner = e->u.index.base->array_inner_len;
        if (base_arr_inner == 0) {
            const RsExpr *ib = e->u.index.base;
            if (ib->type == RS_TY_PTR && ib->struct_id >= 0 &&
                (size_t)ib->struct_id < l->mod->ptr_count)
                base_arr_inner = l->mod->ptrs[ib->struct_id].arr_inner_len;
            else if (ib->type == RS_TY_SLICE && ib->struct_id >= 0 &&
                     (size_t)ib->struct_id < l->mod->slice_count)
                base_arr_inner = l->mod->slices[ib->struct_id].arr_inner_len;
        }
        bool flat_row = base_arr_inner > 0 && base.type.kind == RS_TY_ARRAY;
        Wire addr;
        if (flat_row) {
            unsigned stride = layout(l, el).size * (unsigned)base_arr_inner;
            addr = op2(OP_ADD, base.w, op2(OP_MUL, i, num(stride)));
        } else {
            addr = indexed(l, base.w, el, i);
        }
        if (!e->u.index.is_range && flat_row) return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN || is_fat_ptr(t)) ? fetch(l, t, addr, 0) : value(t, addr);
        if (!e->u.index.is_range) {
            if (e->u.index.implicit_for && t.kind == RS_TY_PTR &&
                (el.kind != RS_TY_PTR || t.id != el.id))
                return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN || is_fat_ptr(t)) ? fetch(l, t, addr, 0) : value(t, addr);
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
            Type el = (Type){inner->type, inner->struct_id, inner->elem_type,
                             inner->elem_struct_id, inner->array_len};
            if (base.type.kind == RS_TY_PTR && base.type.id >= 0 &&
                (size_t)base.type.id < l->mod->ptr_count &&
                l->mod->ptrs[base.type.id].elem_type == RS_TY_STRUCT &&
                l->mod->ptrs[base.type.id].elem_struct_id >= 0 &&
                (size_t)l->mod->ptrs[base.type.id].elem_struct_id < l->mod->struct_count)
                base.type = type(RS_TY_STRUCT, l->mod->ptrs[base.type.id].elem_struct_id);
            if (base.type.kind == RS_TY_STRUCT && base.type.id >= 0 &&
                (size_t)base.type.id < l->mod->struct_count) {
                const RsStructDef *bsd = &l->mod->structs[base.type.id];
                bool wrapper =
                    lower_container_name_starts(bsd->name, bsd->name_len, "Box") ||
                    lower_container_name_starts(bsd->name, bsd->name_len, "Arc") ||
                    lower_container_name_starts(bsd->name, bsd->name_len, "Rc") ||
                    lower_container_name_starts(bsd->name, bsd->name_len, "RefCell") ||
                    lower_container_name_starts(bsd->name, bsd->name_len, "Mutex");
                if (wrapper && bsd->template_arg_count >= 1) {
                    RsTypeKind ity = bsd->template_args[0];
                    if (ity == RS_TY_ARRAY) {
                        Wire ptr = load(scalar(RS_TY_PTR), base.w, 0);
                        return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN) ? fetch(l, t, indexed(l, ptr, el, i), 0) : value(t, indexed(l, ptr, el, i));
                    }
                    if (ity == RS_TY_SLICE) {
                        Wire ptr = load(scalar(RS_TY_PTR), base.w, 0);
                        return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN) ? fetch(l, t, indexed(l, ptr, el, i), 0) : value(t, indexed(l, ptr, el, i));
                    }
                }
                bool vec_like =
                    lower_container_name_starts(bsd->name, bsd->name_len, "Vec") ||
                    lower_container_name_starts(bsd->name, bsd->name_len, "VecDeque");
                if (vec_like && bsd->template_arg_count >= 1) {
                    Wire vh = load(scalar(RS_TY_PTR), base.w, 0);
                    Wire ptr = vec_data_of(l, vh);
                    return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN) ? fetch(l, t, indexed(l, ptr, el, i), 0) : value(t, indexed(l, ptr, el, i));
                }
            }
            if (base.type.kind == RS_TY_PTR && base.type.id >= 0 &&
                (size_t)base.type.id < l->mod->ptr_count) {
                Type bt = base.type;
                base.type = element(l, bt);
                if (base.type.kind == RS_TY_ARRAY) {
                    return value(t, indexed(l, base.w, el, i));
                }
                if (base.type.kind == RS_TY_SLICE) {
                    Wire ptr = base.hi != WIRE_NONE
                                   ? base.w
                                   : load(scalar(RS_TY_PTR), base.w, 0);
                    return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN) ? fetch(l, t, indexed(l, ptr, el, i), 0) : value(t, indexed(l, ptr, el, i));
                }
            }
            if (el.kind == RS_TY_INFER) el = element(l, base.type);
            Wire addr = indexed(l, base.w, el, i);
            return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN) ? fetch(l, t, addr, 0) : value(t, addr);
        }
        if (inner->constant && const_is_storage_static(l, inner->constant - 1)) {
            return (Value){t, static_global_addr(l, inner->constant - 1),
                           WIRE_NONE};
        }
        if (inner->kind == RS_EXPR_VAR && !inner->constant &&
            inner->binding < l->count &&
            rs_slice_eq(l->local_names[inner->binding], l->local_name_lens[inner->binding], inner->u.var.name, inner->u.var.len) &&
            l->locals[inner->binding].memory) {
            Binding b = l->locals[inner->binding];
            return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN) ? fetch(l, t, b.value.w, 0) : (Value){t, b.value.w, WIRE_NONE};
        }
        if (inner->kind == RS_EXPR_FIELD) {
            Value base = expression(l, inner->u.field.base);
            Type bt = base.type;
            if (bt.kind == RS_TY_PTR && bt.id >= 0 &&
                (size_t)bt.id < l->mod->ptr_count &&
                l->mod->ptrs[bt.id].elem_type == RS_TY_STRUCT &&
                l->mod->ptrs[bt.id].elem_struct_id >= 0)
                bt = type(RS_TY_STRUCT, l->mod->ptrs[bt.id].elem_struct_id);
            if (bt.kind == RS_TY_STRUCT && bt.id >= 0 &&
                (size_t)bt.id < l->mod->struct_count &&
                (size_t)inner->u.field.index < l->mod->structs[bt.id].field_count) {
                Layout bl = layout(l, bt);
                return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN) ? fetch(l, t, offset(base.w, (int)bl.offsets[inner->u.field.index]), 0) : (Value){t, offset(base.w, (int)bl.offsets[inner->u.field.index]), WIRE_NONE};
            }
        }
        if (inner->kind == RS_EXPR_TUPLE_INDEX) {
            Value base = expression(l, inner->u.tuple_index.base);
            Type bt = base.type;
            if (bt.kind == RS_TY_PTR && bt.id >= 0 &&
                (size_t)bt.id < l->mod->ptr_count) {
                const RsPtrDef *pd = &l->mod->ptrs[bt.id];
                if (pd->elem_type == RS_TY_TUPLE || pd->elem_type == RS_TY_STRUCT)
                    bt = type(pd->elem_type, pd->elem_struct_id);
            }
            bool in_range =
                (bt.kind == RS_TY_TUPLE && bt.id >= 0 &&
                 (size_t)bt.id < l->mod->tuple_count &&
                 inner->u.tuple_index.index < l->mod->tuples[bt.id].count) ||
                (bt.kind == RS_TY_STRUCT && bt.id >= 0 &&
                 (size_t)bt.id < l->mod->struct_count &&
                 inner->u.tuple_index.index <
                     l->mod->structs[bt.id].field_count);
            if (in_range) {
                Layout bl = layout(l, bt);
                return (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN) ? fetch(l, t, offset(base.w, (int)bl.offsets[inner->u.tuple_index.index]), 0) : (Value){t, offset(base.w, (int)bl.offsets[inner->u.tuple_index.index]), WIRE_NONE};
            }
        }
        if (inner->kind == RS_EXPR_UNARY &&
            inner->u.unary.op == RS_UN_DEREF) {
            /* Reborrowing a slice or dyn value keeps its fat-pointer half
             * (length or vtable); taking the place address alone would drop
             * it. */
            Value bv = expression(l, inner->u.unary.operand);
            for (int uu = 0; uu < 4; uu++) {
                if (bv.type.kind != RS_TY_STRUCT || bv.type.id < 0 ||
                    (size_t)bv.type.id >= l->mod->struct_count)
                    break;
                const RsStructDef *uwd = &l->mod->structs[bv.type.id];
                if (uwd->template_arg_count < 1) break;
                bool uww = lower_container_name_starts(uwd->name, uwd->name_len, "Rc") ||
                           lower_container_name_starts(uwd->name, uwd->name_len, "Arc") ||
                           lower_container_name_starts(uwd->name, uwd->name_len, "RefCell") ||
                           lower_container_name_starts(uwd->name, uwd->name_len, "Mutex");
                if (!uww) break;
                Type it = lower_shared_inner_type(uwd);
                Wire h = load(scalar(RS_TY_PTR), bv.w, 0);
                bv = fetch(l, it, h, 0);
            }
            if (is_fat_ptr(bv.type)) return (Value){t, bv.w, bv.hi};

            if (bv.type.kind == RS_TY_SLICE || bv.type.kind == RS_TY_DYN)
                return (Value){t, bv.w, bv.hi};
            /* `&*box` for a slice/dyn pointee: the fat pair lives
             * inline in the Box frame. */
            if (bv.type.kind == RS_TY_STRUCT && bv.type.id >= 0 &&
                (size_t)bv.type.id < l->mod->struct_count &&
                lower_container_name_starts(
                    l->mod->structs[bv.type.id].name,
                    l->mod->structs[bv.type.id].name_len, "Box")) {
                Type bpt;
                if (lower_box_pointee(l, bv.type, &bpt) &&
                    (bpt.kind == RS_TY_SLICE || bpt.kind == RS_TY_DYN))
                    return fetch(l, t, bv.w, 0);
            }
            /* &*string/vec: the slice pair itself. */

            if ((t.kind == RS_TY_SLICE || is_fat_ptr(t) || t.kind == RS_TY_PTR) &&

                ((bv.type.kind == RS_TY_STRUCT && bv.type.id >= 0 &&

                  (size_t)bv.type.id < l->mod->struct_count &&

                  (lower_container_name_starts(l->mod->structs[bv.type.id].name,

                                             l->mod->structs[bv.type.id].name_len, "String") ||

                   lower_container_name_starts(l->mod->structs[bv.type.id].name,

                                             l->mod->structs[bv.type.id].name_len, "Vec"))) ||

                 (bv.type.kind == RS_TY_PTR && bv.type.id >= 0 &&

                  (size_t)bv.type.id < l->mod->ptr_count &&

                  l->mod->ptrs[bv.type.id].elem_type == RS_TY_STRUCT &&

                  l->mod->ptrs[bv.type.id].elem_struct_id >= 0 &&

                  (size_t)l->mod->ptrs[bv.type.id].elem_struct_id < l->mod->struct_count &&

                  (lower_container_name_starts(

                       l->mod->structs[l->mod->ptrs[bv.type.id].elem_struct_id].name,

                       l->mod->structs[l->mod->ptrs[bv.type.id].elem_struct_id].name_len, "String") ||

                   lower_container_name_starts(

                       l->mod->structs[l->mod->ptrs[bv.type.id].elem_struct_id].name,

                       l->mod->structs[l->mod->ptrs[bv.type.id].elem_struct_id].name_len, "Vec"))))) {

                if (t.kind == RS_TY_PTR && t.id >= 0 &&
                    (size_t)t.id < l->mod->ptr_count &&
                    l->mod->ptrs[t.id].elem_type == RS_TY_STRUCT) {
                    /* Thin &String/&Vec target: the result is the
                     * place address, not the fat slice pair (which
                     * pattern deref would misread as a String frame
                     * at the data pointer). */
                    return (Value){t, bv.w, WIRE_NONE};
                }
                Wire data9, len9;


                str_ptr_len(l, inner->u.unary.operand, bv, &data9, &len9);

                return (Value){t, data9, len9};

            }


            /* `&*place` is the address of the place, whether the operand is a
             * pointer or a borrowed value. */
            Wire addr = WIRE_NONE;
            unsigned off = 0;
            Type lt = t;
            lvalue_addr(l, inner, &addr, &off, &lt);
            return (Value){t, offset(addr, (int)off), WIRE_NONE};
        }
        Value v = expression(l, inner);
        /* &mut slice-pair / iter-struct temp as &mut dyn Iterator:
         * materialize (or tag) a real iter frame so dyn_method
         * can dispatch by iter_def with persistent POS state. */
        if (t.kind == RS_TY_PTR && t.id >= 0 &&
            (size_t)t.id < l->mod->ptr_count &&
            l->mod->ptrs[t.id].elem_type == RS_TY_DYN &&
            l->mod->ptrs[t.id].elem_struct_id >= 0 &&
            (size_t)l->mod->ptrs[t.id].elem_struct_id < l->mod->dyn_count) {
            const RsDynDef *dd9 = &l->mod->dyns[l->mod->ptrs[t.id].elem_struct_id];
            if (lower_trait_name_eq(dd9->trait_name, dd9->trait_len,
                                    "Iterator", 8)) {
                if (v.type.kind == RS_TY_STRUCT && v.type.id >= 0 &&
                    (size_t)v.type.id < l->mod->struct_count &&
                    l->mod->structs[v.type.id].iter_def > 0) {
                    const RsStructDef *isd9 = &l->mod->structs[v.type.id];
                    return (Value){t, v.w,
                                   num(lower_type_hash(isd9->name,
                                                       isd9->name_len))};
                }
                if (v.type.kind == RS_TY_SLICE) {
                    Value itf9 = iter_slice_from_value_ex(l, v, -1);
                    uint32_t bsz9 = layout(l, itf9.type).size;
                    if (!bsz9) bsz9 = 1;
                    Wire sz9 = num(bsz9);
                    Wire mem9 = call(l, true,
                                     runtime_alloc_fn("malloc", 1, true),
                                     scalar(RS_TY_PTR), &sz9, 1);
                    put(l, mem9, 0, itf9);
                    const RsStructDef *isd9 = &l->mod->structs[itf9.type.id];
                    return (Value){t, mem9,
                                   num(lower_type_hash(isd9->name,
                                                       isd9->name_len))};
                }
            }
        }
        /* Borrow of a sized struct place where a DST instance of the

         * same generic struct is expected: rebuild the destination

         * frame with the unsized trailing field as an inline fat

         * pair (see convert()). */

        if (t.kind == RS_TY_PTR && v.type.kind == RS_TY_STRUCT &&

            t.id >= 0 && (size_t)t.id < l->mod->ptr_count &&

            v.type.id >= 0 && (size_t)v.type.id < l->mod->struct_count) {

            const RsPtrDef *pd9 = &l->mod->ptrs[t.id];


            if (pd9->elem_type == RS_TY_STRUCT &&

                pd9->elem_struct_id >= 0 &&

                (size_t)pd9->elem_struct_id < l->mod->struct_count &&

                pd9->elem_struct_id != v.type.id &&

                l->mod->structs[pd9->elem_struct_id].is_instance &&

                l->mod->structs[v.type.id].is_instance &&

                l->mod->structs[pd9->elem_struct_id].template_sid >= 0 &&

                l->mod->structs[pd9->elem_struct_id].template_sid ==

                    l->mod->structs[v.type.id].template_sid) {

                int sp9 = rs_intern_ptr(l->mod, RS_TY_STRUCT, v.type.id,

                                        pd9->is_mut);

                if (sp9 >= 0)

                    return convert(l, t, value(type(RS_TY_PTR, sp9), v.w));

            }

        }

        if (t.kind == RS_TY_DYN && v.type.kind != RS_TY_DYN)
            return convert(l, t, v);
        /* A closure name denotes a function item, not a local with storage.
         * Materialize a slot holding the function address so `&mut closure`
         * has something to point at (captures are forwarded by the alias call
         * path; through a reference only the address is available). */
        if (inner->kind == RS_EXPR_VAR && t.kind == RS_TY_PTR &&
            v.type.kind == RS_TY_PTR &&
            find_local_binding(l, inner->u.var.name, inner->u.var.len) < 0 &&
            find_fn_idx(l->mod, inner) >= 0) {
            Wire slot = frame(l, scalar(RS_TY_PTR));
            store(scalar(RS_TY_PTR), slot, 0, v.w);
            return (Value){t, slot, WIRE_NONE};
        }
        /* `&rvalue` needs storage of its own: the rvalue has no address, so
         * returning its wire would hand out the value as a pointer. */
        /* Calls are not places for scalar results: their wire is the
         * value, not an address.  Record/slice results keep their frame
         * or fat-pair representation via the exclusions below. */
        bool place =
            inner->kind == RS_EXPR_VAR || inner->kind == RS_EXPR_FIELD ||
            inner->kind == RS_EXPR_INDEX ||
            inner->kind == RS_EXPR_TUPLE_INDEX ||
            (inner->kind == RS_EXPR_UNARY &&
             inner->u.unary.op == RS_UN_DEREF);
        if (!place &&
            !(inner->constant && const_is_storage_static(l, inner->constant - 1)) &&
            !record(l, v.type) &&
            v.type.kind != RS_TY_SLICE && v.type.kind != RS_TY_DYN &&
            !pair(v.type)) {
            Wire slot = frame(l, v.type);
            store(v.type, slot, 0, v.w);
            /* Keep the rvalue's hi word (closure fid+1 for dyn Fn
             * dispatch, fat-pair lengths): dropping it here made
             * &mut closure-literal arguments lose their identity. */
            return (Value){t, slot, v.hi};
        }
        return (Value){t, v.w, v.type.kind == RS_TY_ARRAY ? num(v.type.len) : v.hi};
    }
    case RS_EXPR_PATH: return path_expr(l, e);
    case RS_EXPR_MATCH: return match_expr(l, e, t);
    case RS_EXPR_METHOD_CALL:
                return method(l, e);
    case RS_EXPR_AWAIT: {
        Value v = expression(l, e->u.await_expr.expr);
        if (t.kind == RS_TY_UNKNOWN || t.kind == RS_TY_INFER)
            return default_value(l, t);
        if (v.type.kind == t.kind &&
            (v.type.kind != RS_TY_STRUCT && v.type.kind != RS_TY_ENUM &&
             v.type.kind != RS_TY_PTR && v.type.kind != RS_TY_SLICE
                 ? true : v.type.id == t.id))
            return v;
        if (v.type.kind == RS_TY_PTR &&
            (t.kind == RS_TY_STRUCT || t.kind == RS_TY_ENUM))
            return convert(l, t, v);
        if (rs_type_is_unresolved(v.type.kind)) return default_value(l, t);
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
        return default_value(l, t);
    }
    case RS_EXPR_TRY: {
        if (e->u.try_expr.expr->type != RS_TY_ENUM)
            return default_value(l, t);
        Value v = expression(l, e->u.try_expr.expr);
        int ok = e->u.try_expr.ok_variant;
        unsigned good = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, v), num(ok)), good);
        Type ret = type(l->fn->ret_type, l->fn->ret_struct_id);
        Value early = v;
        if (v.type.kind == RS_TY_ENUM && ret.kind == RS_TY_ENUM &&
            v.type.id >= 0 && (size_t)v.type.id < l->mod->enum_count &&
            ret.id >= 0 && (size_t)ret.id < l->mod->enum_count &&
            v.type.id != ret.id) {
            const RsEnumDef *sed = &l->mod->enums[v.type.id];
            const RsEnumDef *ded = &l->mod->enums[ret.id];
            int sn = rs_find_enum_variant(sed, "None", 4);
            int dn = rs_find_enum_variant(ded, "None", 4);
            int se = rs_find_enum_variant(sed, "Err", 3);
            int de = rs_find_enum_variant(ded, "Err", 3);
            if (sn >= 0 && dn >= 0) {
                Wire dest = frame(l, ret);
                tag_store(l, dest, ret, num(dn));
                if (ded->variants[dn].has_payload)
                    put(l, dest, layout(l, ret).offsets[0],
                        default_value(l, variant_type(&ded->variants[dn])));
                early = value(ret, dest);
            } else if (se >= 0 && de >= 0) {
                Wire dest = frame(l, ret);
                tag_store(l, dest, ret, num(de));
                Type spt = variant_type(&sed->variants[se]);
                Type dpt = variant_type(&ded->variants[de]);
                Value ev = payload(l, v, se);
                {
                    Value dev;
                    if (spt.kind == dpt.kind && spt.id == dpt.id) {
                        dev = ev;
                    } else if (ev.type.kind == RS_TY_VOID) {
                        /* Unreachable error path (e.g. ? on an uninhabited
                         * error type): zero-fill rather than requiring
                         * Default on the destination payload. */
                        if (record(l, dpt) ||
                            (dpt.kind == RS_TY_ENUM && dpt.id >= 0)) {
                            Wire z = frame(l, dpt);
                            copy_bytes(z, WIRE_NONE, layout(l, dpt).size);
                            dev = value(dpt, z);
                        } else {
                            dev = value(dpt, num(0));
                        }
                    } else {
                        const RsFn *from_fn = lower_find_from_fn(l, dpt, ev.type);
                        if (from_fn) {
                            Wire fargv[2];
                            unsigned fn_n = 0;
                            fargv[fn_n++] = ev.w;
                            if (pair(ev.type)) fargv[fn_n++] = ev.hi;
                            dev = call_fn_value(l, (int)(from_fn - l->mod->fns),
                                                dpt, fargv, fn_n);
                        } else {
                            dev = convert(l, dpt, ev);
                        }
                    }
                    put(l, dest, layout(l, ret).offsets[0], dev);
                }
                early = value(ret, dest);
            } else {
                early = convert(l, ret, v);
            }
        } else {
            early = convert(l, ret, v);
        }
        return_value(l, early);
        mark(good);
        return payload(l, v, ok);
    }
    case RS_EXPR_ASSERT: {
        if (e->u.assert_expr.cond->kind == RS_EXPR_BOOL &&
            !e->u.assert_expr.cond->u.bool_val) {
            /* panic!/todo!/unimplemented!/assert!(false): unwind to the
             * nearest registered handler (scope cleanup / thread
             * boundary) instead of exiting the process. */
            Wire ln = num((int64_t)e->span.line);
            call(l, true, runtime("cf_rust_panic", false), scalar(RS_TY_VOID), &ln, 1);
            unsigned done = label();
            jump(done);
            mark(done);
            return unit();
        }
        unsigned good = label();
        branch(OP_BRNZ, expression(l, e->u.assert_expr.cond).w, good);
        fail(l, e->span.line);
        mark(good);
        return unit();
    }
    case RS_EXPR_DEFAULT:
        return default_value(l, t);
    case RS_EXPR_RANGE: {
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_STRUCT && rt.id >= 0 &&
            (size_t)rt.id < l->mod->struct_count &&
            l->mod->structs[rt.id].iter_def == 0 &&
            l->mod->structs[rt.id].field_count >= 2 &&
            RS_STR_PREFIX(l->mod->structs[rt.id].name, l->mod->structs[rt.id].name_len, "Range")) {
            Layout rl = layout(l, rt);
            Wire dest = frame(l, rt);
            copy_bytes(dest, WIRE_NONE, rl.size);
            const RsStructField *fs = &l->mod->structs[rt.id].fields[0];
            const RsStructField *fe = &l->mod->structs[rt.id].fields[1];
            Type st = field_type(fs), et = field_type(fe);
            Value lo = e->u.range_expr.lo ? expression(l, e->u.range_expr.lo)
                                          : value(st, num(0));
            Value hi = e->u.range_expr.hi ? expression(l, e->u.range_expr.hi)
                                          : value(et, num(0));
            put(l, dest, (int)rl.offsets[0], convert(l, st, lo));
            put(l, dest, (int)rl.offsets[1], convert(l, et, hi));
            return value(rt, dest);
        }
        return iter_range(l, e);
    }
    case RS_EXPR_AT_PATTERN:
        return unit();
    case RS_EXPR_SIZEOF:
    case RS_EXPR_ALIGNOF: {
        Type st = (Type){e->elem_type, e->struct_id, e->u.sizeof_elem,
                         e->elem_struct_id, e->array_len};
        if (st.kind == RS_TY_ARRAY) {
            /* size_of/align_of must not allocate: compute from the
             * element layout in 64-bit (huge arrays overflow the
             * allocating layout's guard by design). */
            uint64_t total = 1;
            Type el = st;
            while (el.kind == RS_TY_ARRAY) {
                total *= (uint64_t)el.len;
                el = element(l, el);
            }
            Layout elr = layout(l, el);
            uint64_t res = e->kind == RS_EXPR_SIZEOF
                               ? total * (uint64_t)elr.size
                               : (uint64_t)elr.align;
            return value(t, num(res));
        }
        Layout lr = layout(l, st);
        return value(t, num(e->kind == RS_EXPR_SIZEOF ? lr.size : lr.align));
    }
    case RS_EXPR_OFFSETOF: {
        Type ft = (Type){e->elem_type, e->struct_id, e->u.sizeof_elem,
                         e->elem_struct_id, e->array_len};
        uint64_t off = 0;
        for (size_t si = 0; si < e->u.offset_of.count; si++) {
            const RsFieldSel *sel = &e->u.offset_of.sels[si];
            Layout fl = layout(l, ft);
            size_t idx = sel->index;
            Type next = ft;
            if (!sel->is_index) {
                if (ft.kind == RS_TY_STRUCT && ft.id >= 0 &&
                    (size_t)ft.id < l->mod->struct_count) {
                    const RsStructDef *sd = &l->mod->structs[ft.id];
                    idx = sd->field_count;
                    for (size_t fi = 0; fi < sd->field_count; fi++) {
                        if (rs_slice_eq(sd->fields[fi].name, sd->fields[fi].name_len, sel->name, sel->name_len)) {
                            idx = fi;
                            break;
                        }
                    }
                    if (idx < sd->field_count)
                        next = field_type(&sd->fields[idx]);
                } else if (ft.kind == RS_TY_TUPLE && ft.id >= 0 &&
                           (size_t)ft.id < l->mod->tuple_count) {
                    const RsTupleDef *td = &l->mod->tuples[ft.id];
                    idx = td->count;
                    for (size_t ti = 0; ti < td->count; ti++) {
                        if (td->count > 0 && sel->name_len > 0 &&
                            sel->name[0] == '_') {
                            size_t n = strtoul(sel->name + 1, NULL, 10);
                            if (n == ti) { idx = ti; break; }
                        }
                    }
                    if (idx < td->count) next = tuple_elem_type(td, idx);
                } else {
                    idx = 0;
                }
            } else if (ft.kind == RS_TY_TUPLE && ft.id >= 0 &&
                       (size_t)ft.id < l->mod->tuple_count) {
                const RsTupleDef *td = &l->mod->tuples[ft.id];
                if (idx < td->count) next = tuple_elem_type(td, idx);
            } else if (ft.kind == RS_TY_STRUCT && ft.id >= 0 &&
                       (size_t)ft.id < l->mod->struct_count) {
                const RsStructDef *sd = &l->mod->structs[ft.id];
                if (idx < sd->field_count) next = field_type(&sd->fields[idx]);
            }
            if (idx >= (ft.kind == RS_TY_STRUCT && ft.id >= 0
                            ? l->mod->structs[ft.id].field_count
                            : ft.kind == RS_TY_TUPLE && ft.id >= 0
                                  ? l->mod->tuples[ft.id].count
                                  : 1))
                break;
            off += fl.offsets[idx];
            ft = next;
        }
        return value(t, num(off));
    }
    case RS_EXPR_SIZEOF_VAL:
    case RS_EXPR_ALIGN_VAL: {
        Value v = expression(l, e->u.sizeof_val.expr);
        Type ot = expr_type(e->u.sizeof_val.expr);
        bool is_align = e->kind == RS_EXPR_ALIGN_VAL;
        /* `&array` is coerced to a slice without a length here; the array
         * type itself still has one. */
        const RsExpr *arg = e->u.sizeof_val.expr;
        if (arg && arg->kind == RS_EXPR_BORROW && arg->u.borrow.expr &&
            arg->u.borrow.expr->type == RS_TY_ARRAY) {
            Layout la = layout(l, expr_type(arg->u.borrow.expr));
            return value(t, num(is_align ? (la.align ? la.align : 1) : la.size));
        }
        {
            int dst_sid = -1;
            if (ot.kind == RS_TY_PTR && ot.id >= 0 &&
                (size_t)ot.id < l->mod->ptr_count) {
                const RsPtrDef *pdv = &l->mod->ptrs[ot.id];
                if (pdv->elem_type == RS_TY_STRUCT &&
                    pdv->elem_struct_id >= 0 &&
                    (size_t)pdv->elem_struct_id < l->mod->struct_count)
                    dst_sid = pdv->elem_struct_id;
            } else if (ot.kind == RS_TY_STRUCT && ot.id >= 0 &&
                       (size_t)ot.id < l->mod->struct_count) {
                dst_sid = ot.id;
            }
            if (dst_sid >= 0 && struct_has_unsized_tail(l->mod, dst_sid)) {
                const RsStructDef *dsd = &l->mod->structs[dst_sid];
                size_t last = dsd->field_count - 1;
                Type lt = field_type(&dsd->fields[last]);
                Wire count = num(0);
                if (lt.kind == RS_TY_SLICE) {
                    Layout fl = layout(l, type(RS_TY_STRUCT, dst_sid));
                    Value pairv = fetch(l, lt, v.w, (int)fl.offsets[last]);
                    count = pairv.hi != WIRE_NONE ? pairv.hi : num(0);
                }
                uint32_t off = 0, algn = 1;
                for (size_t fi = 0; fi < last; fi++) {
                    Type ft = field_type(&dsd->fields[fi]);
                    Layout fl = layout(l, ft);
                    if (fl.align > algn) algn = fl.align;
                    off = aligned(l, off, fl.align);
                    off += fl.size;
                }
                Type tel = lt.kind == RS_TY_SLICE ? element(l, lt) : scalar(RS_TY_U8);
                Layout tl = layout(l, tel);
                uint32_t talign = tl.align ? tl.align : 1;
                if (talign > algn) algn = talign;
                off = aligned(l, off, talign);
                if (is_align) return value(t, num(algn ? algn : 1));
                Wire bytes = op2(OP_MUL, count, num(tl.size));
                Wire rawsz = op2(OP_ADD, num(off), bytes);
                if (algn > 1) {
                    rawsz = op2(OP_AND,
                                op2(OP_ADD, rawsz, num(algn - 1)),
                                num(~(int64_t)(algn - 1)));
                }
                return value(t, rawsz);
            }
        }
        if (ot.kind == RS_TY_SLICE) {
            Type el = element(l, ot);
            Layout lel = layout(l, el);
            if (is_align) return value(t, num(lel.align ? lel.align : 1));
            return value(t, op2(OP_MUL, num(lel.size), v.hi));
        }
        if (ot.kind == RS_TY_PTR) ot = element(l, ot);
        Layout lo = layout(l, ot);
        return value(t, num(is_align ? (lo.align ? lo.align : 1) : lo.size));
    }
    }
    cf_micro_diag_error_at(e->span.line, e->span.col, "unhandled expression");
}
