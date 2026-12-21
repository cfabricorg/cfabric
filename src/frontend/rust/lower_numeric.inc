/* Integer extension is explicit at typed boundaries. The frontend permits
 * promoted arithmetic on bytes and halfwords (e.g. summing RGB components). */
static Wire narrow(Type t, Wire w) {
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

static Value convert(Lower *l, Type t, Value v) {
    Type from = v.type;
    if (t.kind == RS_TY_VOID) return unit();
    if (from.kind == RS_TY_VOID)
        cf_micro_diag_error_at(l->span.line, l->span.col, "expected a value");
    if (t.kind == RS_TY_SLICE && from.kind == RS_TY_SLICE) {
        const RsSliceDef *dst = &l->mod->slices[t.id], *src = &l->mod->slices[from.id];
        if (src->elem_type != RS_TY_INFER && dst->elem_type != RS_TY_INFER &&
            (dst->elem_type != src->elem_type || dst->elem_struct_id != src->elem_struct_id))
            cf_micro_diag_error_at(l->span.line, l->span.col, "slice element type mismatch");
        if (dst->is_mut && !src->is_mut)
            cf_micro_diag_error_at(l->span.line, l->span.col, "expected mutable slice");
        v.type = t;
        return v;
    }
    if (t.kind == RS_TY_DYN && from.kind == RS_TY_DYN) {
        const RsDynDef *dst = &l->mod->dyns[t.id], *src = &l->mod->dyns[from.id];
        if (dst->is_mut && !src->is_mut)
            cf_micro_diag_error_at(l->span.line, l->span.col, "expected mutable dyn reference");
        if (dst->trait_len != src->trait_len ||
            memcmp(dst->trait_name, src->trait_name, dst->trait_len) != 0)
            cf_micro_diag_error_at(l->span.line, l->span.col, "dyn trait mismatch");
        v.type = t;
        return v;
    }
    if (t.kind == RS_TY_DYN &&
        (from.kind == RS_TY_PTR || from.kind == RS_TY_STRUCT || from.kind == RS_TY_ENUM) &&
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
        int impl_id = -1;
        for (size_t i = 0; i < l->mod->trait_impl_count; i++) {
            const RsTraitImpl *ti = &l->mod->trait_impls[i];
            if (ti->trait_len == dd->trait_len &&
                memcmp(ti->trait_name, dd->trait_name, dd->trait_len) == 0 &&
                ti->type_len == tl && memcmp(ti->type_name, tn, tl) == 0) {
                impl_id = (int)i;
                break;
            }
        }
        if (impl_id < 0)
            cf_micro_diag_error_at(l->span.line, l->span.col,
                                   "type '%.*s' does not implement trait '%.*s'",
                                   (int)tl, tn, (int)dd->trait_len, dd->trait_name);
        return (Value){t, v.w, num((uint64_t)impl_id)};
    }
    if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_PTR &&
        from.id >= 0 && (size_t)from.id < l->mod->ptr_count &&
        l->mod->ptrs[from.id].elem_type == RS_TY_STRUCT &&
        l->mod->ptrs[from.id].elem_struct_id == t.id) {
        return value(t, v.w);
    }
    if (t.kind == RS_TY_ARRAY && from.kind == RS_TY_ARRAY &&
        (t.elem == RS_TY_INFER || from.elem == RS_TY_INFER)) {
        return from.elem != RS_TY_INFER ? v : (Value){t, v.w, v.hi};
    }
    if (t.kind == RS_TY_SLICE && from.kind >= RS_TY_I8 && from.kind <= RS_TY_USIZE) {
        return (Value){t, v.w, num(0)};
    }
    if (t.kind == RS_TY_PTR && from.kind == RS_TY_SLICE) {
        return value(t, v.w);
    }
    if (t.kind == RS_TY_PTR && record(l, from)) {
        return value(t, v.w);
    }
    if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_STRUCT &&
        t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
        from.id >= 0 && (size_t)from.id < l->mod->struct_count &&
        l->mod->structs[t.id].name_len >= 5 &&
        memcmp(l->mod->structs[t.id].name, "Box__", 5) == 0 &&
        l->mod->structs[from.id].name_len >= 5 &&
        memcmp(l->mod->structs[from.id].name, "Box__", 5) == 0 &&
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
                if (ti->trait_len == dd->trait_len &&
                    memcmp(ti->trait_name, dd->trait_name, dd->trait_len) == 0 &&
                    ti->type_len == tl && memcmp(ti->type_name, tn, tl) == 0) {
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
    if (record(l, t) || record(l, from) || t.kind == RS_TY_SLICE || from.kind == RS_TY_SLICE) {
        if (t.kind != from.kind || (t.kind != RS_TY_ARRAY && t.id != from.id) ||
            (t.kind == RS_TY_ARRAY && (t.len != from.len || t.elem != from.elem ||
                                       (t.elem >= RS_TY_STRUCT && t.elem_id != from.elem_id))))
            cf_micro_diag_error_at(l->span.line, l->span.col,
                                   "incompatible aggregate types (want %d/%d, got %d/%d)",
                                   (int)t.kind, t.id, (int)from.kind, from.id);
        return v;
    }
    Wire w = v.w;
    if (wide(t)) {
        if (fp(from)) cf_micro_diag_error_at(l->span.line, l->span.col, "float to 128-bit cast unsupported");
        Wire hi = wide(from) ? v.hi : uns(from) ? num(0) : shift(OP_ASR_IMM, w, 63);
        return (Value){t, w, hi};
    }
    if (fp(t)) {
        if (wide(from)) cf_micro_diag_error_at(l->span.line, l->span.col, "128-bit to float cast unsupported");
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
    Value x = get(q), y = get(r);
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
    Value result = get(rem ? r : q);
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

static Value binary(Lower *l, RsBinaryOp op, Value a, Value b) {
    Type t = a.type;
    if (wide(t)) return wide_binary(l, op, a, b);
    if ((op == RS_BIN_EQ || op == RS_BIN_NEQ) &&
        (t.kind == RS_TY_SLICE || t.kind == RS_TY_ARRAY) &&
        (b.type.kind == RS_TY_SLICE || b.type.kind == RS_TY_ARRAY)) {
        Wire len_a = (t.kind == RS_TY_SLICE) ? a.hi : num(t.len);
        Wire len_b = (b.type.kind == RS_TY_SLICE) ? b.hi : num(b.type.len);
        Type el_a = element(l, t);
        Type el_b = element(l, b.type);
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
        Value va = fetch(l, el_a, indexed(l, a.w, el_a, i), 0);
        Value vb = fetch(l, el_b, indexed(l, b.w, el_b, i), 0);
        Wire elem_eq = equal_values(l, va, vb, el_a);
        branch(OP_BRZ, elem_eq, done);
        write_slot(idx.value.w, op2(OP_ADD, i, num(1)));
        jump(loop);
        mark(done);
        Wire out = read_slot(scalar(RS_TY_BOOL), res.value.w);
        if (op == RS_BIN_NEQ) out = op1(OP_LNOT, out);
        return value(scalar(RS_TY_BOOL), out);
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
    if (record(l, t) || record(l, b.type) || pair(b.type) || pair(t) ||
        a.w == WIRE_NONE || b.w == WIRE_NONE)
        cf_micro_diag_error_at(l->span.line, l->span.col, "expected scalar operands");
    if (fp(t) || fp(b.type)) {
        if (!fp(t)) t = b.type;
        a = convert(l, t, a);
        b = convert(l, t, b);
        if (op >= RS_BIN_EQ)
            return value(scalar(RS_TY_BOOL), node(OP_FCMP, FLAG_PURE | FLAG_BOOL |
                         (t.kind == RS_TY_F32 ? FLAG_F32 : 0), op - RS_BIN_EQ, a.w, b.w, WIRE_NONE, 0));
        if (op > RS_BIN_DIV) cf_micro_diag_error_at(l->span.line, l->span.col, "invalid float operation");
        return value(t, node(OP_FADD + op, FLAG_PURE | flags(t), 0, a.w, b.w, WIRE_NONE, 0));
    }
    if (op >= RS_BIN_EQ) {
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
    if (width(t) == 32) w = narrow(t, w);
    cf_ir_set_node_bits(w, width(t), uns(t));
    return value(t, w);
}

static Wire equal_values(Lower *l, Value a, Value b, Type t) {
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        const RsStructDef *sd = &l->mod->structs[t.id];
        Layout r = layout(l, t);
        Wire result = num(1);
        for (size_t i = 0; i < sd->field_count; i++) {
            Type ft = field_type(&sd->fields[i]);
            Value fa = fetch(l, ft, a.w, (int)r.offsets[i]);
            Value fb = fetch(l, ft, b.w, (int)r.offsets[i]);
            Wire cond = equal_values(l, fa, fb, ft);
            result = op2(OP_AND, result, cond);
        }
        return result;
    }
    if (t.kind == RS_TY_TUPLE && t.id >= 0 &&
        (size_t)t.id < l->mod->tuple_count) {
        const RsTupleDef *td = &l->mod->tuples[t.id];
        Layout r = layout(l, t);
        Wire result = num(1);
        for (size_t i = 0; i < td->count; i++) {
            Type ft = type(td->types[i], td->struct_ids[i]);
            Value fa = fetch(l, ft, a.w, (int)r.offsets[i]);
            Value fb = fetch(l, ft, b.w, (int)r.offsets[i]);
            Wire cond = equal_values(l, fa, fb, ft);
            result = op2(OP_AND, result, cond);
        }
        return result;
    }
    if (t.kind == RS_TY_ARRAY) {
        Layout r = layout(l, t);
        Type el = element(l, t);
        unsigned esz = layout(l, el).size;
        Wire result = num(1);
        for (size_t i = 0; i < t.len; i++) {
            Value fa = fetch(l, el, a.w, (int)(i * esz));
            Value fb = fetch(l, el, b.w, (int)(i * esz));
            Wire cond = equal_values(l, fa, fb, el);
            result = op2(OP_AND, result, cond);
        }
        (void)r;
        return result;
    }
    if (t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[t.id];
        Wire ta = load(scalar(RS_TY_I32), a.w, 0);
        Wire tb = load(scalar(RS_TY_I32), b.w, 0);
        Wire result = cmp(CC_EQ, ta, tb);
        Layout r = layout(l, t);
        for (size_t i = 0; i < ed->variant_count; i++) {
            const RsEnumVariant *ev = &ed->variants[i];
            if (!ev->has_payload) continue;
            Type pt = variant_type(ev);
            Value pa = fetch(l, pt, a.w, (int)r.offsets[0]);
            Value pb = fetch(l, pt, b.w, (int)r.offsets[0]);
            Wire cond = equal_values(l, pa, pb, pt);
            Wire not_this = cmp(CC_NE, ta, num((int64_t)i));
            result = op2(OP_AND, result, op2(OP_OR, not_this, cond));
        }
        return result;
    }
    if (t.kind == RS_TY_SLICE) return binary(l, RS_BIN_EQ, a, b).w;
    return binary(l, RS_BIN_EQ, a, b).w;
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

static Value numeric_method(Lower *l, const RsExpr *e, Value a, Value *args) {
    Type t = a.type;
    unsigned bits = width(t);
    Wire x = a.w, w;
    const char *name = e->u.method_call.name;
    size_t len = e->u.method_call.name_len;
    if (named(name, len, "min") || named(name, len, "max") || named(name, len, "clamp")) {
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            bool min = i || named(name, len, "min");
            Value b = convert(l, t, args[i]);
            Wire test = binary(l, min ? RS_BIN_LT : RS_BIN_GT, a, b).w;
            a.w = mux(test, a.w, b.w);
        }
        return a;
    }
    if (named(name, len, "abs")) w = uns(t) ? x : op1(OP_ABS, x);
    else if (named(name, len, "clone")) return a;
    else if (named(name, len, "wrapping_neg")) w = op1(OP_NEG, x);
    else if (named(name, len, "swap_bytes")) w = swap_bytes(x, bits);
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
        if (named(name, len, "count_ones")) w = op1(OP_POPCNT, x);
        else if (named(name, len, "leading_zeros")) w = op2(OP_SUB, op1(OP_CLZ, x), num(64 - bits));
        else w = op1(OP_CTZ, bits == 64 ? x : op2(OP_OR, x, num(UINT64_C(1) << bits)));
        return value(scalar(RS_TY_U32), w);
    } else {
        Wire y = convert(l, t, args[0]).w;
        if (named(name, len, "checked_add") || named(name, len, "checked_sub") ||
            named(name, len, "checked_mul") || named(name, len, "checked_div")) {
            Type ot = expr_type(e);
            Wire dest = frame(l, ot);
            Wire r = x, ok = num(1);
            if (named(name, len, "checked_sub")) {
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
            store(scalar(RS_TY_I32), dest, 0, mux(ok, num(1), num(0)));
            store(t, dest, layout(l, ot).offsets[0], r);
            return value(ot, dest);
        }
        if (named(name, len, "wrapping_add")) w = op2(OP_ADD, x, y);
        else if (named(name, len, "wrapping_sub")) w = op2(OP_SUB, x, y);
        else if (named(name, len, "wrapping_mul")) w = op2(OP_MUL, x, y);
        else if (named(name, len, "saturating_add") || named(name, len, "saturating_sub"))
            w = saturate(t, x, y, name[11] == 's');
        else {
            if (bits < 64) x = op2(OP_AND, x, num(UINT64_MAX >> (64 - bits)));
            if (named(name, len, "rotate_right")) y = op1(OP_NEG, y);
            Wire n = op2(OP_AND, y, num(bits - 1));
            Wire inv = op2(OP_AND, op1(OP_NEG, y), num(bits - 1));
            w = op2(OP_OR, op2(OP_SHL, x, n), op2(OP_LSR, x, inv));
        }
    }
    return value(t, narrow(t, w));
}
