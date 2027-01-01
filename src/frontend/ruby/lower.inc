static Value assignment(Lower *l, Expr *x) {
    Expr *dst = x->a;
    Local *local = NULL;
    Field *member = NULL;
    Value base = {0}, old = {0};
    uint16_t index = WIRE_NONE;
    int offset = 0, type = 0;
    bool compound = x->op != '=';
    if (dst->tag == IDENT) {
        if (IS(dst->text, "self") || isupper((unsigned char)dst->text.ptr[0]))
            fail("expected a local variable");
        local = lookup(l, dst->text);
        if (compound) {
            if (!local)
                fail("uninitialized variable '%.*s'", CF_STR_FMT(dst->text));
            old = read_slot(l, *local);
        }
    } else if (dst->tag == IVAR || dst->tag == INDEX) {
        if (dst->tag == IVAR) {
            base = self_value(l);
            if (compound || !IS(l->method->def->text, "initialize"))
                member = field(l, base.type, dst, 0);
        } else {
            base = lower_expr(l, dst->a);
            if (kind(base.type) == HASH)
                member = field(l, base.type, dst->b, 0);
            else if (kind(base.type) == ARRAY) {
                type = unit.layouts[base.type].element;
                index = index_wire(l, base, dst->b).w;
                offset = 8;
            } else {
                fail("expected array or hash");
            }
        }
        if (member) {
            type = member->type;
            offset = field_offset(base.type, member);
        }
        if (compound)
            old = load(l, type, base.w, index, offset);
    } else {
        fail("invalid assignment target");
    }
    Value v = lower_expr(l, x->b);
    if (compound)
        v = binary(l, x->text.ptr[0], old, v);
    if (dst->tag == IDENT) {
        if (!local)
            local = bind(l, dst->text, v.type);
        write_slot(l, *local, v);
    } else {
        if (!type) {
            member = field(l, base.type, dst, v.type);
            offset = field_offset(base.type, member);
        } else if (v.type != type) {
            fail("assignment changes element type");
        }
        store(l, base.w, index, offset, v);
    }
    return v;
}

static Value binary_expr(Lower *l, Expr *x) {
    Value a = lower_expr(l, x->a);
    if (x->op == AND || x->op == OR) {
        bool is_and = x->op == AND;
        if (a.type != BOOL || x->a->tag == TRUE_K || x->a->tag == FALSE_K) {
            bool falsey = a.type == NIL || x->a->tag == FALSE_K;
            if (falsey == is_and)
                return a;
            return lower_expr(l, x->b);
        }
        Local out = slot(l, BOOL);
        write_slot(l, out, a);
        int done = label(l);
        branch(l, is_and ? OP_BRZ : OP_BRNZ, a.w, done);
        int count = l->count;
        Value b = lower_expr(l, x->b);
        l->count = count;
        /* AUDIT[ORANGE] RUBY-07 (source): dynamic &&/|| rejects non-bool RHS */
        if (b.type != BOOL)
            fail("short-circuit expression has different result types");
        write_slot(l, out, b);
        mark(l, done);
        return read_slot(l, out);
    }
    if (x->op == POW) {
        /* AUDIT[ORANGE] RUBY-13 (source): POW requires literal exp and wraps silently (2**63) */
        if (x->b->tag != LITERAL || x->b->op || (a.type != INT && a.type != FLOAT))
            fail("power requires a nonnegative literal integer exponent");
        int64_t n = x->b->bits;
        Value result = integer(l, 1);
        if (a.type == FLOAT)
            result = as_float(l, result);
        while (n > 0) {
            if (n & 1)
                result = binary(l, '*', result, a);
            n >>= 1;
            if (n)
                a = binary(l, '*', a, a);
        }
        return result;
    }
    Value b = lower_expr(l, x->b);
    return binary(l, x->op, a, b);
}

static void record_return(Lower *l, int type) {
    if (l->method->result && l->method->result != type)
        fail("inconsistent method return types");
    l->method->result = type;
}

static Value lower_if(Lower *l, Expr *x, bool wanted, bool tail) {
    int other = label(l), done = label(l);
    Value cond = truth(l, lower_expr(l, x->a));
    branch(l, x->op == UNLESS ? OP_BRNZ : OP_BRZ, cond.w, other);
    int count = l->count;
    Local out = {0};
    Value a = body(l, x->b, wanted);
    if (a.type != DEAD) {
        if (wanted) {
            if (tail)
                record_return(l, a.type);
            out = slot(l, a.type);
            write_slot(l, out, a);
        }
        jump(l, done);
    }
    /* AUDIT[ORANGE] RUBY-08 (source): restores l->count after if/while, diverging from Ruby scope */
    l->count = count;
    mark(l, other);
    Value b = body(l, x->c, wanted);
    /* AUDIT[ORANGE] RUBY-08 (source): restores l->count after if/while, diverging from Ruby scope */
    l->count = count;
    if (wanted && b.type != DEAD) {
        if (a.type == DEAD)
            out = slot(l, b.type);
        else if (a.type != b.type)
            fail("conditional branches have different types");
        write_slot(l, out, b);
    }
    mark(l, done);
    if (a.type == DEAD && b.type == DEAD)
        return value(DEAD, 0);
    return wanted ? read_slot(l, out) : nil(l);
}

static Value loop(Lower *l, Expr *x) {
    int prev_count = l->count, prev_stop = l->stop, prev_again = l->again;
    bool prev_map = l->mapping, prev_value = l->iterator_value;
    l->mapping = l->iterator_value = false;
    l->stop = label(l);
    l->again = label(l);
    mark(l, l->again);
    Value cond = truth(l, lower_expr(l, x->a));
    branch(l, x->tag == UNTIL ? OP_BRNZ : OP_BRZ, cond.w, l->stop);
    body(l, x->b, false);
    jump(l, l->again);
    mark(l, l->stop);
    l->count = prev_count;
    l->stop = prev_stop;
    l->again = prev_again;
    l->mapping = prev_map;
    l->iterator_value = prev_value;
    return nil(l);
}

static Value lower_node(Lower *l, Expr *x, bool wanted, bool tail) {
    switch (x->tag) {
    case LITERAL:
        return constant(l, x->op ? FLOAT : INT, x->bits);
    case NIL_K:
        return nil(l);
    case TRUE_K:
    case FALSE_K:
        return constant(l, BOOL, x->tag == TRUE_K);
    case STRING:
    case SYMBOL:
        return text_literal(l, x);
    case INTERPOLATE: {
        Value s = to_string(l, lower_expr(l, x->a));
        for (Expr *part = x->a->next; part; part = part->next) {
            Value piece = to_string(l, lower_expr(l, part));
            s = concat(l, s, piece);
        }
        return s;
    }
    case ARRAY:
        return array_literal(l, x);
    case HASH:
        return hash_literal(l, x);
    case INDEX: {
        Value obj = lower_expr(l, x->a);
        if (kind(obj.type) == HASH) {
            Field *f = field(l, obj.type, x->b, 0);
            return load(l, f->type, obj.w, WIRE_NONE, field_offset(obj.type, f));
        }
        if (kind(obj.type) != ARRAY)
            fail("expected array or hash");
        Value index = index_wire(l, obj, x->b);
        return load(l, unit.layouts[obj.type].element, obj.w, index.w, 8);
    }
    case IVAR: {
        Value self = self_value(l);
        Field *f = field(l, self.type, x, 0);
        return load(l, f->type, self.w, WIRE_NONE, field_offset(self.type, f));
    }
    case IDENT: {
        if (IS(x->text, "self") && IS(l->method->def->text, "initialize"))
            fail("self cannot escape during initialization");
        Local *local = lookup(l, x->text);
        return local ? read_slot(l, *local) : application(l, x);
    }
    case CALL:
        return x->c ? iteration(l, x, wanted) : application(l, x);
    case BINARY:
        return binary_expr(l, x);
    case UNARY: {
        Value a = lower_expr(l, x->a);
        if (x->op == '!')
            return unary(l, BOOL, OP_LNOT, truth(l, a));
        if (x->op == '~' && a.type == INT)
            return unary(l, INT, OP_BITNOT, a);
        if ((a.type != INT && a.type != FLOAT) || x->op == '~')
            fail("invalid unary operand");
        return x->op == '+' ? a : unary(l, a.type, a.type == FLOAT ? OP_FNEG : OP_NEG, a);
    }
    case ASSIGN:
        return assignment(l, x);
    case IF:
        return lower_if(l, x, wanted, tail);
    case WHILE:
    case UNTIL:
        return loop(l, x);
    case BREAK:
    case NEXT:
        if (l->stop < 0 || l->mapping)
            fail("break and next require a loop or each/times block");
        if (x->tag == BREAK && l->iterator_value)
            fail("cannot use an iterator result with break");
        jump(l, x->tag == BREAK ? l->stop : l->again);
        return value(DEAD, 0);
    case RETURN: {
        if (!l->method->id)
            fail("return outside a method");
        if (l->method->owner && IS(l->method->def->text, "initialize"))
            fail("early return in initialize is unsupported");
        Value result = x->a ? lower_expr(l, x->a) : nil(l);
        record_return(l, result.type);
        node(l, OP_RET, flags(result.type), 0, result.w, WIRE_NONE, 0);
        return value(DEAD, 0);
    }
    case CLASS:
    case DEF:
        if (l->method->id || l->depth != 1)
            fail("nested declarations are unsupported");
        return nil(l);
    default:
        fail("unsupported expression");
    }
}

static Value lower(Lower *l, Expr *x, bool wanted, bool tail) {
    if (++l->depth > MAX_DEPTH)
        error_at(x, "expression too deep");
    Expr *prev = l->at;
    l->at = x;
    Value v = lower_node(l, x, wanted, tail);
    l->at = prev;
    l->depth--;
    return v;
}
static Value lower_expr(Lower *l, Expr *x) {
    Value v = lower(l, x, true, false);
    if (v.type == DEAD)
        error_at(x, "expected a value");
    return v;
}
static Value body(Lower *l, Expr *x, bool wanted) {
    if (!x)
        return nil(l);
    Value result = {0};
    for (; x; x = x->next) {
        if (l->core && CF_DEBUG)
            cf_debug_at(x->line, x->col);
        if (!l->method->id && !l->depth)
            unit.current = x;
        bool last = wanted && !x->next;
        result = lower(l, x, last, last && !l->depth);
        if (result.type == DEAD)
            break;
    }
    return result;
}

static void lower_method(Method *method, IPCore *core) {
    Lower state = {.method = method, .core = core, .at = method->def, .stop = -1, .again = -1};
    Lower *l = &state;
    if (core) {
        core->start_node = g_cf.node_count;
        if (unit.context) {
            l->failed = label(l);
            if (method->id) {
                l->context = read_slot(l, slot(l, STR)).w;
            } else {
                core->local_mem_bytes = 16;
                l->context = node(l, OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, 0);
                store(l, l->context, WIRE_NONE, 0, integer(l, 0));
                store(l, l->context, WIRE_NONE, 8, integer(l, 0));
            }
        }
    }
    if (method->owner)
        bind(l, CF_STR_LIT("self"), method->owner);
    int i = 0;
    for (Expr *param = method->def->a; param; param = param->next)
        bind(l, param->text, method->types[i++]);
    Value result = body(l, method->def->b, method->id != 0);
    if (method->id) {
        if (method->owner && IS(method->def->text, "initialize") &&
            l->initialized != unit.layouts[method->owner].count)
            fail("inconsistent field initialization");
        if (result.type != DEAD) {
            record_return(l, result.type);
            node(l, OP_RET, flags(result.type), 0, result.w, WIRE_NONE, 0);
        }
        if (core && unit.context) {
            mark(l, l->failed);
            Value zero = constant(l, method->result, 0);
            node(l, OP_RET, flags(zero.type), 0, zero.w, WIRE_NONE, 0);
        }
    } else if (core) {
        if (unit.context)
            mark(l, l->failed);
        if (unit.heap)
            release_all(l);
        Value code = unit.context ? load(l, INT, l->context, WIRE_NONE, 8) : integer(l, 0);
        node(l, OP_RET, 0, 0, code.w, WIRE_NONE, 0);
    }
    if (core)
        core->end_node = g_cf.node_count;
}
