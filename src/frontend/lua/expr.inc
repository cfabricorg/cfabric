static void numeric(Parser *p, Value a) {
    if (a.k != NUM)
        fail("expected a number");
}
static Value to_num(Parser *p, Value v) { return op(p, NUM, OP_ITOF, v.w, WIRE_NONE); }
static Value to_int(Parser *p, Value v) {
    numeric(p, v);
    return op(p, INT, OP_FTOI, v.w, WIRE_NONE);
}
/* AUDIT[ORANGE] LUA-05 (source): literal-only '..' concat, 4KiB cap, unguarded strchr on NUL */
static Value literal(Parser *p) {
    char buf[4096];
    size_t n = 0;
    for (;;) {
        CfStr s = p->c.text;
        if (p->c.tok != TEXT)
            fail("only literal string concatenation is supported");
        size_t width = bracket_width(s.ptr);
        size_t begin = width ? width : 1;
        size_t end = s.len - begin;
        if (width && begin < end && s.ptr[begin] == '\r')
            begin++;
        if (width && begin < end && s.ptr[begin] == '\n')
            begin++;
        for (size_t i = begin; i < end; i++) {
            char ch = s.ptr[i];
            if (width && ch == '\r') {
                if (i + 1 < end && s.ptr[i + 1] == '\n')
                    i++;
                ch = '\n';
            } else if (!width && ch == '\\' &&
                       (isdigit((unsigned char)s.ptr[i + 1]) || s.ptr[i + 1] == 'x')) {
                bool hex = s.ptr[i + 1] == 'x';
                if (hex)
                    i++;
                int value = 0, digits = 0;
                while (i + 1 < end && digits < (hex ? 2 : 3)) {
                    int d = tolower((unsigned char)s.ptr[i + 1]);
                    if (hex ? !isxdigit(d) : !isdigit(d))
                        break;
                    value = value * (hex ? 16 : 10) + (isdigit(d) ? d - '0' : d - 'a' + 10);
                    digits++;
                    i++;
                }
                if ((hex && digits != 2) || value > 255)
                    fail("invalid byte escape");
                if (!value)
                    fail("embedded NUL bytes are unsupported");
                ch = (char)value;
            } else if (!width && ch == '\\') {
                const char *esc = "nrtabfv\\\"'";
                const char *e = strchr(esc, s.ptr[++i]);
                if (!e)
                    fail("unsupported string escape");
                ch = "\n\r\t\a\b\f\v\\\"'"[e - esc];
            }
            if (n >= sizeof buf - 1)
                fail("string literal too long");
            buf[n++] = ch;
        }
        lex(&p->c);
        if (!take(p, CONCAT))
            break;
    }
    buf[n] = 0;
    return string(p, buf);
}

/* LuaJIT BitOp rounds inputs to the nearest integer (ties to even).
 * The double at 1.5 * 2^52 has unit spacing throughout the 32-bit range. */
/* AUDIT[GREEN] LUA-10 (source): exact LuaJIT BitOp round-to-nearest-even semantics */
static Value bit_input(Parser *p, Value v) {
    numeric(p, v);
    double n;
    if (known_number(p, v, &n)) {
        double biased = n + 6755399441055744.0;
        uint64_t bits;
        memcpy(&bits, &biased, sizeof bits);
        return integer(p, (int32_t)bits);
    }
    Value bias = number(p, 6755399441055744.0);
    Value rounded = op(p, NUM, OP_FADD, v.w, bias.w);
    return to_int(p, op(p, NUM, OP_FSUB, rounded.w, bias.w));
}
static Value bit_call(Parser *p, CfStr key, Value *a, int n) {
    if (IS(key, "rol") || IS(key, "ror")) {
        if (n != 2)
            fail("rotation needs two arguments");
        Value x = op(p, INT, OP_AND, bit_input(p, a[0]).w, integer(p, UINT32_MAX).w);
        Value count = op(p, INT, OP_AND, bit_input(p, a[1]).w, integer(p, 31).w);
        Value inverse = op(p, INT, OP_SUB, integer(p, 32).w, count.w);
        bool left = IS(key, "rol");
        Value lo = op(p, INT, OP_LSR, x.w, left ? inverse.w : count.w);
        Value hi = op(p, INT, OP_SHL, x.w, left ? count.w : inverse.w);
        Value bits = op(p, INT, OP_OR, hi.w, lo.w);
        return to_num(p, op(p, INT, OP_SXTW, bits.w, WIRE_NONE));
    }
    if (IS(key, "bswap")) {
        if (n != 1)
            fail("bswap needs one argument");
        Value x = bit_input(p, a[0]);
        Value bits = integer(p, 0);
        for (int i = 0; i < 4; i++) {
            Value b = op(p, INT, OP_LSR, x.w, integer(p, i * 8).w);
            b = op(p, INT, OP_AND, b.w, integer(p, 255).w);
            b = op(p, INT, OP_SHL, b.w, integer(p, (3 - i) * 8).w);
            bits = op(p, INT, OP_OR, bits.w, b.w);
        }
        return to_num(p, op(p, INT, OP_SXTW, bits.w, WIRE_NONE));
    }
    bool unary = IS(key, "bnot") || IS(key, "tobit");
    bool shift = IS(key, "lshift") || IS(key, "rshift") || IS(key, "arshift");
    if ((unary && n != 1) || (shift && n != 2) || !n)
        fail("wrong bit function arity");
    int code = IS(key, "band")     ? OP_AND
               : IS(key, "bor")    ? OP_OR
               : IS(key, "bxor")   ? OP_XOR
               : IS(key, "lshift") ? OP_SHL
               : IS(key, "rshift") ? OP_LSR
                                   : OP_ASR;
    if (!unary && !shift && code == OP_ASR)
        fail("unsupported bit operation");
    Value x = bit_input(p, a[0]);
    if (IS(key, "bnot"))
        x = op(p, INT, OP_XOR, x.w, integer(p, -1).w);
    for (int i = 1; i < n; i++) {
        Value y = bit_input(p, a[i]);
        if (shift) {
            y = op(p, INT, OP_AND, y.w, integer(p, 31).w);
            if (code == OP_LSR)
                x = op(p, INT, OP_AND, x.w, integer(p, UINT32_MAX).w);
            if (code == OP_ASR)
                x = op(p, INT, OP_SXTW, x.w, WIRE_NONE);
        }
        x = op(p, INT, code, x.w, y.w);
    }
    return to_num(p, op(p, INT, OP_SXTW, x.w, WIRE_NONE));
}
static Value math_call(Parser *p, CfStr key, Value *a, int n) {
    for (int i = 0; i < n; i++)
        numeric(p, a[i]);
    if (n && (IS(key, "min") || IS(key, "max"))) {
        Value x = a[0];
        for (int i = 1; i < n; i++)
            x = op(p, NUM, IS(key, "min") ? OP_FMIN : OP_FMAX, x.w, a[i].w);
        return x;
    }
    if (n == 2 && IS(key, "atan2"))
        return external(p, "atan2", NUM, a, n);
    if (n == 2 && IS(key, "fmod"))
        return external(p, "fmod", NUM, a, n);
    if (n == 2 && IS(key, "pow"))
        return external(p, "pow", NUM, a, n);
    if (n != 1)
        fail("wrong math function arity");
    if (IS(key, "abs"))
        return op(p, NUM, OP_FABS, a[0].w, WIRE_NONE);
    if (IS(key, "sqrt"))
        return op(p, NUM, OP_FSQRT, a[0].w, WIRE_NONE);
    if (IS(key, "floor"))
        return op(p, NUM, OP_FFLOOR, a[0].w, WIRE_NONE);
    if (IS(key, "ceil")) {
        Value neg = op(p, NUM, OP_FNEG, a[0].w, WIRE_NONE);
        return op(p, NUM, OP_FNEG, op(p, NUM, OP_FFLOOR, neg.w, WIRE_NONE).w, WIRE_NONE);
    }
    if (IS(key, "deg") || IS(key, "rad")) {
        double factor = IS(key, "deg") ? 180.0 / 3.141592653589793 : 3.141592653589793 / 180.0;
        return op(p, NUM, OP_FMUL, a[0].w, number(p, factor).w);
    }
    static const char *const funcs[] = {"sin",  "cos",  "tan",  "exp",  "log",  "log10",
                                        "asin", "acos", "atan", "sinh", "cosh", "tanh"};
    for (unsigned i = 0; i < sizeof funcs / sizeof *funcs; i++)
        if (cf_str_eq(key, cf_str_cstr(funcs[i])))
            return external(p, funcs[i], NUM, a, n);
    fail("unsupported math function");
}
static Definition *find_def(CfStr s) {
    for (int i = 1; i < unit.ndefs; i++)
        if (cf_str_eq(unit.defs[i].name, s))
            return &unit.defs[i];
    return NULL;
}
/* AUDIT[ORANGE] LUA-06 (source): hard-matched builtins; io.write stmt-only; no varargs */
static Value application(Parser *p, CfStr s, bool statement) {
    CfStr key = {0};
    Local *local = lookup(p, s);
    if (local && local->k == BIT_MODULE && p->c.tok == '.')
        s = CF_STR_LIT("bit");
    else if (local)
        fail("local '%.*s' is not callable", CF_STR_FMT(s));
    if (take(p, '.'))
        key = name(p);
    if (IS(s, "math") && IS(key, "pi"))
        return number(p, 3.141592653589793);
    if (IS(s, "math") && IS(key, "huge"))
        return number(p, HUGE_VAL);
    Value a[ARGS];
    int n = 0;
    if (p->c.tok == TEXT)
        a[n++] = literal(p);
    else {
        need(p, '(', "'('");
        if (!take(p, ')')) {
            do {
                if (n == ARGS)
                    fail("too many arguments");
                a[n++] = expr(p, 1);
            } while (take(p, ','));
            need(p, ')', "')'");
        }
    }
    if (!key.len) {
        Definition *d = find_def(s);
        if (d)
            return invoke(p, d, a, n);
        if (IS(s, "print")) {
            print_values(p, a, n, true);
            return constant(p, NIL, 0);
        }
        if (IS(s, "type") && n == 1) {
            Kind k = a[0].k;
            return string(p, k == NUM     ? "number"
                             : k == STR   ? "string"
                             : k == BOOL  ? "boolean"
                             : k == ARRAY ? "table"
                                          : "nil");
        }
    } else {
        if (IS(s, "io") && IS(key, "write") && statement) {
            for (int i = 0; i < n; i++)
                if (a[i].k != STR && a[i].k != NUM)
                    fail("io.write expects strings or numbers");
            print_values(p, a, n, false);
            return constant(p, NIL, 0);
        }
        if (IS(s, "math"))
            return math_call(p, key, a, n);
        if (IS(s, "bit"))
            return bit_call(p, key, a, n);
        if (IS(s, "string") && IS(key, "len") && n == 1 && a[0].k == STR)
            return to_num(p, external(p, "strlen", INT, a, 1));
    }
    fail("unknown function '%.*s'", CF_STR_FMT(s));
}

/* Dense tables have fixed extent and never escape their stack frame. */
static Value table(Parser *p) {
    p->fn->effects = true;
    /* Assign the offset after lowering all elements. A call in an
     * initializer may itself allocate a temporary table. */
    Value a = val(ARRAY, node(p, OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, 0));
    while (p->c.tok != '}') {
        Value v = expr(p, 1);
        numeric(p, v);
        emit(p, OP_MEM_ST, FLAG_FLOAT, MEM_F64, a.w, WIRE_NONE, v.w, a.len * 8);
        a.len++;
        if (!take(p, ',') && !take(p, ';'))
            break;
    }
    need(p, '}', "'}'");
    if (p->core) {
        unsigned bytes = a.len ? a.len * 8 : 8;
        /* AUDIT[ORANGE] LUA-09 (source): unsigned underflow if local_mem_bytes > 32768 */
        if (bytes > 32768 - p->core->local_mem_bytes)
            fail("table storage limit exceeded");
        g_cf.nodes[a.w].imm = p->core->local_mem_bytes;
        p->core->local_mem_bytes += bytes;
    }
    return a;
}
/* AUDIT[ORANGE] LUA-13 (source): dense arrays only; dynamic OOB calls abort() */
static uint16_t index_wire(Parser *p, Value a) {
    if (a.k != ARRAY)
        fail("expected a dense table");
    Local *l = p->c.tok == NAME ? lookup(p, p->c.text) : NULL;
    if (l && l->limit && l->limit <= a.len) {
        Cursor next = p->c;
        lex(&next);
        if (next.tok == ']') {
            p->c = next;
            lex(&p->c);
            if (l->iteration)
                return integer(p, l->iteration - 1).w;
            return node(p, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, l->index);
        }
    }
    Value k = expr(p, 1);
    need(p, ']', "']'");
    double n;
    if (known_number(p, k, &n)) {
        if (!(n >= 1 && n <= a.len && (int)n == n))
            fail("index outside dense table");
        return integer(p, (int)n - 1).w;
    }
    Value i = to_int(p, k);
    Value idx = op(p, INT, OP_SUB, i.w, integer(p, 1).w);
    Value exact = cmp(p, CC_EQ, k, to_num(p, i));
    Value inside = cmp(p, CC_LO, idx, integer(p, a.len));
    int ok = label(p);
    branch(p, OP_BRNZ, op(p, BOOL, OP_AND, exact.w, inside.w).w, ok);
    external(p, "abort", INT, NULL, 0);
    mark(p, ok);
    return idx.w;
}
static Value primary(Parser *p) {
    if (p->c.tok == NUMBER) {
        double n = p->c.num;
        lex(&p->c);
        return number(p, n);
    }
    if (p->c.tok == TEXT)
        return literal(p);
    if (take(p, TRUE_K))
        return constant(p, BOOL, 1);
    if (take(p, FALSE_K))
        return constant(p, BOOL, 0);
    if (take(p, NIL_K))
        return constant(p, NIL, 0);
    if (take(p, '{'))
        return table(p);
    if (take(p, '(')) {
        Value v = expr(p, 1);
        need(p, ')', "')'");
        return v;
    }
    if (take(p, '-')) {
        Value v = expr(p, 7);
        numeric(p, v);
        return op(p, NUM, OP_FNEG, v.w, WIRE_NONE);
    }
    if (take(p, NOT))
        return cmp(p, CC_EQ, truth(p, expr(p, 7)), integer(p, 0));
    if (take(p, '#')) {
        Value v = expr(p, 7);
        if (v.k == ARRAY)
            return number(p, v.len);
        if (v.k == STR)
            return to_num(p, external(p, "strlen", INT, &v, 1));
        fail("expected a string or table");
    }
    CfStr s = name(p);
    if (p->c.tok == '(' || p->c.tok == '.' || p->c.tok == TEXT)
        return application(p, s, false);
    Local *l = lookup(p, s);
    if (!l)
        fail("unknown local '%.*s'", CF_STR_FMT(s));
    Value v = read_local(p, l);
    if (take(p, '[')) {
        uint16_t i = index_wire(p, v);
        /* AUDIT[ORANGE] LUA-08 (source): FLAG_PURE on mutable table OP_MEM_LD load */
        return val(NUM, node(p, OP_MEM_LD, FLAG_FLOAT | FLAG_PURE, MEM_AUX(MEM_F64, 3), v.w, i, 0));
    }
    return v;
}
static int precedence(int t) {
    if (t == OR)
        return 1;
    if (t == AND)
        return 2;
    if (t == EQ || t == NE || t == '<' || t == '>' || t == LE || t == GE)
        return 3;
    if (t == '+' || t == '-')
        return 5;
    if (t == '*' || t == '/' || t == '%')
        return 6;
    return t == '^' ? 8 : 0;
}
static Value binary(Parser *p, int t, Value a, Value b) {
    if (precedence(t) == 3) {
        int cc = t == EQ    ? CC_EQ
                 : t == NE  ? CC_NE
                 : t == '<' ? CC_LT
                 : t == '>' ? CC_GT
                 : t == LE  ? CC_LE
                            : CC_GE;
        if (a.k != b.k) {
            if (t == EQ || t == NE)
                return constant(p, BOOL, t == NE);
            fail("incompatible comparison");
        }
        if (a.k == STR) {
            Value args[] = {a, b};
            return cmp(p, cc, external(p, "strcmp", INT, args, 2), integer(p, 0));
        }
        if (a.k != NUM && t != EQ && t != NE)
            fail("invalid ordered comparison");
        return cmp(p, cc, a, b);
    }
    numeric(p, a);
    numeric(p, b);
    if (t == '%') {
        Value q = op(p, NUM, OP_FDIV, a.w, b.w);
        Value f = op(p, NUM, OP_FFLOOR, q.w, WIRE_NONE);
        return op(p, NUM, OP_FSUB, a.w, op(p, NUM, OP_FMUL, f.w, b.w).w);
    }
    if (t == '^') {
        double exponent;
        if (known_number(p, b, &exponent)) {
            if (exponent == 2)
                return op(p, NUM, OP_FMUL, a.w, a.w);
            if (exponent == 1)
                return a;
            if (exponent == 0)
                return number(p, 1);
        }
        Value args[] = {a, b};
        return external(p, "pow", NUM, args, 2);
    }
    return op(p, NUM, t == '+' ? OP_FADD : t == '-' ? OP_FSUB : t == '*' ? OP_FMUL : OP_FDIV, a.w, b.w);
}
static Value expr(Parser *p, int min) {
    if (++p->depth > MAX_DEPTH)
        fail("expression nesting too deep");
    Value a = primary(p);
    while (precedence(p->c.tok) >= min) {
        int t = p->c.tok, prec = precedence(t);
        lex(&p->c);
        if (t == AND || t == OR) {
            /* Only booleans have runtime-dependent truthiness in this subset. */
            if (a.k != BOOL) {
                bool rhs = (a.k != NIL) == (t == AND);
                int done = label(p);
                if (!rhs)
                    jump(p, done);
                Value b = expr(p, prec + 1);
                if (rhs)
                    a = b;
                else
                    mark(p, done);
            } else {
                Local tmp = {.k = BOOL, .slot = slot(p, BOOL)};
                int done = label(p);
                write_local(p, &tmp, a);
                branch(p, t == AND ? OP_BRZ : OP_BRNZ, a.w, done);
                Value b = expr(p, prec + 1);
                if (b.k != BOOL)
                    fail("logical expression needs a single result type");
                write_local(p, &tmp, b);
                mark(p, done);
                a = read_local(p, &tmp);
            }
        } else {
            Value b = expr(p, prec + (t != '^'));
            a = binary(p, t, a, b);
        }
    }
    p->depth--;
    return a;
}
