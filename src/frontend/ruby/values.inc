static Value text_literal(Lower *l, Expr *x) {
    char buf[8192];
    size_t n = 0;
    for (size_t i = 0; i < x->text.len; i++) {
        char c = x->text.ptr[i];
        if (n == sizeof buf - 1)
            fail("string literal too long");
        if (c == '\\' && i + 1 < x->text.len) {
            char next = x->text.ptr[++i];
            if (x->op == '\'' && next != '\\' && next != '\'') {
                i--;
            } else {
                switch (next) {
                case 'n':
                    c = '\n';
                    break;
                case 't':
                    c = '\t';
                    break;
                case 'r':
                    c = '\r';
                    break;
                case '\\':
                case '"':
                case '\'':
                case '#':
                    c = next;
                    break;
                default:
                    fail("unsupported escape sequence");
                }
            }
        }
        buf[n++] = c;
    }
    buf[n] = 0;
    Value v = string(l, buf);
    if (x->tag == SYMBOL)
        v.type = SYM;
    return v;
}

static Value length(Lower *l, Value s) {
    return external(l, "strlen", INT, &s, 1);
}
static Value concat(Lower *l, Value a, Value b) {
    Value n = length(l, a);
    Value m = op(l, INT, OP_ADD, length(l, b), integer(l, 1));
    Value out = allocate(l, op(l, INT, OP_ADD, n, m));
    external(l, "memcpy", STR, (Value[]){out, a, n}, 3);
    Value tail = op(l, STR, OP_ADD, out, n);
    external(l, "memcpy", STR, (Value[]){tail, b, m}, 3);
    return out;
}

static Value format_number(Lower *l, Value v) {
    if (v.type == INT)
        return string(l, "%lld");
    Value whole = compare(l, CC_EQ, v, unary(l, FLOAT, OP_FFLOOR, v));
    Value limit = unary(l, FLOAT, OP_ITOF, integer(l, 1000000000000000LL));
    Value small = compare(l, CC_LT, unary(l, FLOAT, OP_FABS, v), limit);
    /* AUDIT[ORANGE] RUBY-06 (verified): libc printf emits inf/1e+15 instead of Ruby Infinity/1.0e+15 */
    return choose(l, op(l, BOOL, OP_AND, whole, small), string(l, "%.1f"), string(l, "%.15g"));
}
static Value to_string(Lower *l, Value v) {
    switch (v.type) {
    case NIL:
        return string(l, "");
    case STR:
    case SYM:
        return value(STR, v.w);
    case BOOL:
        return choose(l, v, string(l, "true"), string(l, "false"));
    case INT:
    case FLOAT: {
        Value size = integer(l, 64);
        Value buf = allocate(l, size);
        external(l, "snprintf", INT, (Value[]){buf, size, format_number(l, v), v}, 4);
        return buf;
    }
    default:
        fail("cannot convert this value to a string");
    }
}
typedef struct {
    Local counter;
    int start, done;
    Value index, item;
} ArrayLoop;
static ArrayLoop array_begin(Lower *l, Value array) {
    ArrayLoop loop = {.counter = slot(l, INT), .start = label(l), .done = label(l)};
    write_slot(l, loop.counter, integer(l, 0));
    Value count = load(l, INT, array.w, WIRE_NONE, 0);
    mark(l, loop.start);
    loop.index = read_slot(l, loop.counter);
    branch(l, OP_BRZ, compare(l, CC_LT, loop.index, count).w, loop.done);
    loop.item = load(l, unit.layouts[array.type].element, array.w, loop.index.w, 8);
    return loop;
}
static void array_end(Lower *l, ArrayLoop loop) {
    write_slot(l, loop.counter, op(l, INT, OP_ADD, loop.index, integer(l, 1)));
    jump(l, loop.start);
    mark(l, loop.done);
}

static void print_value(Lower *l, Value v, bool newline) {
    if (kind(v.type) == ARRAY) {
        if (!newline)
            fail("print with arrays is unsupported");
        ArrayLoop loop = array_begin(l, v);
        print_value(l, loop.item, true);
        array_end(l, loop);
        return;
    }
    if (v.type == INT || v.type == FLOAT) {
        Value fmt = format_number(l, v);
        external(l, "printf", INT, (Value[]){fmt, v}, 2);
    } else {
        Value s = to_string(l, v);
        external(l, "printf", INT, (Value[]){string(l, "%s"), s}, 2);
        if (newline && v.type == STR) {
            /* puts preserves an existing trailing newline, even for an
             * interpolated string. Never read before an empty string. */
            Value n = length(l, s);
            Value idx = choose(l, n, op(l, INT, OP_SUB, n, integer(l, 1)), n);
            Value last = value(INT, node(l, OP_MEM_LD, 0, MEM_U8, s.w, idx.w, 0));
            int done = label(l);
            branch(l, OP_BRNZ, compare(l, CC_EQ, last, integer(l, '\n')).w, done);
            Value empty = string(l, "");
            external(l, "puts", INT, &empty, 1);
            mark(l, done);
            return;
        }
    }
    if (newline) {
        Value empty = string(l, "");
        external(l, "puts", INT, &empty, 1);
    }
}

static Value as_float(Lower *l, Value v) {
    if (v.type == FLOAT)
        return v;
    if (v.type != INT)
        fail("expected a number");
    return unary(l, FLOAT, OP_ITOF, v);
}

/* C truncates toward zero. Ruby rounds down and gives '%' the divisor's
 * sign, so a nonzero remainder of the wrong sign needs one correction. */
static Value divide(Lower *l, int token, Value a, Value b) {
    Value zero = integer(l, 0);
    check(l, compare(l, CC_NE, b, zero), "Ruby: divided by 0");
    Value min = compare(l, CC_EQ, a, integer(l, INT64_MIN));
    Value neg = compare(l, CC_EQ, b, integer(l, -1));
    check(l, unary(l, BOOL, OP_LNOT, op(l, BOOL, OP_AND, min, neg)), "Ruby: division overflow");
    Value rem = op(l, INT, OP_SMOD, a, b);
    Value signs = compare(l, CC_LT, op(l, INT, OP_XOR, a, b), zero);
    Value adjust = op(l, BOOL, OP_AND, signs, compare(l, CC_NE, rem, zero));
    if (token == '%')
        return op(l, INT, OP_ADD, rem, choose(l, adjust, b, zero));
    return op(l, INT, OP_SUB, op(l, INT, OP_SDIV, a, b), adjust);
}

static Value binary(Lower *l, int t, Value a, Value b) {
    if (t == '+' && a.type == STR && b.type == STR)
        return concat(l, a, b);
    /* AUDIT[ORANGE] RUBY-05 (verified): lossy OP_ITOF int==float comparison at 2^53 */
    if (a.type != b.type && (a.type == FLOAT || a.type == INT) && (b.type == FLOAT || b.type == INT)) {
        a = as_float(l, a);
        b = as_float(l, b);
    }
    if (t == EQ || t == NE || t == '<' || t == '>' || t == GE || t == LE) {
        int cc = t == EQ    ? CC_EQ
                 : t == NE  ? CC_NE
                 : t == '<' ? CC_LT
                 : t == '>' ? CC_GT
                 : t == LE  ? CC_LE
                            : CC_GE;
        /* AUDIT[RED] RUBY-01 (verified): type-mismatch shortcut returns false for distinct hash/array layouts */
        if (a.type != b.type && (t == EQ || t == NE))
            return constant(l, BOOL, t == NE);
        if (a.type != b.type || kind(a.type) == ARRAY || kind(a.type) == HASH)
            fail("unsupported comparison");
        if (a.type == STR || a.type == SYM) {
            a = external(l, "strcmp", INT, (Value[]){a, b}, 2);
            b = integer(l, 0);
        } else if (t != EQ && t != NE && a.type != INT && a.type != FLOAT) {
            fail("expected comparable values");
        }
        return compare(l, cc, a, b);
    }
    if (a.type != b.type || (a.type != INT && a.type != FLOAT))
        fail("expected numeric operands");
    bool fp = a.type == FLOAT;
    switch (t) {
    case '+':
        return op(l, a.type, fp ? OP_FADD : OP_ADD, a, b);
    case '-':
        return op(l, a.type, fp ? OP_FSUB : OP_SUB, a, b);
    case '*':
        return op(l, a.type, fp ? OP_FMUL : OP_MUL, a, b);
    case '/':
        if (fp)
            return op(l, FLOAT, OP_FDIV, a, b);
        break;
    }
    if (fp)
        fail("unsupported Float operator");
    switch (t) {
    case '%':
    case '/':
        return divide(l, t, a, b);
    case '&':
        return op(l, INT, OP_AND, a, b);
    case '|':
        return op(l, INT, OP_OR, a, b);
    case '^':
        return op(l, INT, OP_XOR, a, b);
    case SHL:
    case SHR:
        check(l, compare(l, CC_LO, b, integer(l, 64)), "Ruby: shift count out of range");
        return op(l, INT, t == SHL ? OP_SHL : OP_ASR, a, b);
    default:
        fail("unsupported operator '%.*s'", CF_STR_FMT(l->at->text));
    }
}

static int layout(Lower *l, int tag, Expr *origin, int element) {
    for (int i = FIRST_LAYOUT; i < unit.types; i++) {
        Layout *v = &unit.layouts[i];
        if (v->kind == tag && v->origin == origin && v->element == element)
            return i;
    }
    if (l->core || unit.types == MAX_TYPES)
        fail("type layout limit exceeded");
    int type = unit.types++;
    unit.layouts[type] = (Layout){.kind = tag, .origin = origin, .element = element};
    return type;
}

static Value array_literal(Lower *l, Expr *x) {
    int count = 0;
    for (Expr *item = x->a; item; item = item->next)
        count++;
    /* AUDIT[ORANGE] RUBY-14 (source): empty array defaults to ARRAY<INT>, single-type only */
    Value array = allocate(l, integer(l, (count + 1) * 8));
    store(l, array.w, WIRE_NONE, 0, integer(l, count));
    int type = UNKNOWN, offset = 8;
    for (Expr *item = x->a; item; item = item->next) {
        Value v = lower_expr(l, item);
        if (type && type != v.type)
            fail("array elements must have one static type");
        type = v.type;
        store(l, array.w, WIRE_NONE, offset, v);
        offset += 8;
    }
    return value(layout(l, ARRAY, NULL, type ? type : INT), array.w);
}
static Value index_wire(Lower *l, Value array, Expr *index) {
    Value idx = lower_expr(l, index);
    if (idx.type != INT)
        fail("expected an integer index");
    Value count = load(l, INT, array.w, WIRE_NONE, 0);
    Value neg = compare(l, CC_LT, idx, integer(l, 0));
    idx = choose(l, neg, op(l, INT, OP_ADD, idx, count), idx);
    check(l, compare(l, CC_LO, idx, count), "Ruby: array index out of bounds");
    return idx;
}

static Field *field(Lower *l, int type, Expr *key, int create) {
    Layout *shape = &unit.layouts[type];
    if (shape->kind == HASH && key->tag != SYMBOL && key->tag != STRING)
        fail("expected a literal symbol or string key");
    /* AUDIT[ORANGE] RUBY-11 (source): rejects escaped string keys in hash literals */
    if (key->tag == STRING && memchr(key->text.ptr, '\\', key->text.len))
        fail("escaped hash keys are unsupported");
    for (int i = 0; i < shape->count; i++)
        if (cf_str_eq(key->text, shape->fields[i].name) &&
            (shape->kind != HASH || shape->fields[i].key_tag == key->tag)) {
            if (create && create != shape->fields[i].type)
                fail("field changes static type");
            if (shape->kind == CLASS && IS(l->method->def->text, "initialize") && i >= l->initialized) {
                if (!create || l->depth != 1 || i != l->initialized)
                    fail("field must be initialized unconditionally before use");
                l->initialized++;
            }
            return &shape->fields[i];
        }
    if (!create || l->core)
        fail("unknown field '%.*s'", CF_STR_FMT(key->text));
    if (shape->kind == CLASS) {
        if (l->depth != 1 || l->initialized != shape->count)
            fail("field must be initialized unconditionally before use");
        l->initialized++;
    }
    if (shape->count == MAX_FIELDS)
        fail("too many fields");
    Field *f = &shape->fields[shape->count++];
    *f = (Field){.name = key->text, .type = create, .key_tag = key->tag};
    return f;
}
static int field_offset(int type, Field *f) {
    return (int)(f - unit.layouts[type].fields) * 8;
}
static Value hash_literal(Lower *l, Expr *x) {
    int type = layout(l, HASH, x, l->method->id);
    Value hash = allocate(l, integer(l, unit.layouts[type].count * 8));
    for (Expr *key = x->a; key; key = key->next->next) {
        Value v = lower_expr(l, key->next);
        Field *f = field(l, type, key, v.type);
        store(l, hash.w, WIRE_NONE, field_offset(type, f), v);
    }
    return value(type, hash.w);
}
