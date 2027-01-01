static Expr *find_definition(Expr *scope, int tag, CfStr name) {
    for (Expr *d = scope->b; d; d = d->next)
        if (d->tag == tag && cf_str_eq(d->text, name))
            return d;
    return NULL;
}
static void validate_declarations(Expr *scope) {
    for (Expr *d = scope->b; d; d = d->next) {
        if (scope != unit.root && d->tag != DEF)
            error_at(d, "expected a method definition in class");
        if (d->tag != DEF && d->tag != CLASS)
            continue;
        if (find_definition(scope, d->tag, d->text) != d)
            error_at(d, "duplicate declaration '%.*s'", CF_STR_FMT(d->text));
        if (d->tag == CLASS) {
            if (!isupper((unsigned char)d->text.ptr[0]))
                error_at(d, "class names must start with an uppercase letter");
            validate_declarations(d);
        }
        int count = 0;
        for (Expr *param = d->a; param; param = param->next) {
            if (IS(param->text, "self") || isupper((unsigned char)param->text.ptr[0]))
                error_at(param, "invalid parameter name");
            if (++count > MAX_ARGS)
                error_at(param, "too many parameters");
            for (Expr *prev = d->a; prev != param; prev = prev->next)
                if (cf_str_eq(prev->text, param->text))
                    error_at(param, "duplicate parameter");
        }
    }
}

static Value invoke(Lower *l, Expr *def, Value self, Value *args, int count) {
    int arity = 0;
    for (Expr *p = def->a; p; p = p->next)
        arity++;
    if (arity != count)
        fail("'%.*s' expects %d argument%s", CF_STR_FMT(def->text), arity, arity == 1 ? "" : "s");
    int id;
    for (id = 1; id < unit.count; id++) {
        Method *m = &unit.methods[id];
        if (m->def != def || m->owner != self.type)
            continue;
        int j = 0;
        while (j < count && m->types[j] == args[j].type)
            j++;
        if (j == count)
            break;
    }
    Method *m = &unit.methods[id];
    if (id == unit.count) {
        if (l->core || id == MAX_METHODS || unit.depth == 32)
            fail("method specialization limit reached");
        unit.count++;
        *m = (Method){.def = def, .id = id, .owner = self.type, .count = count};
        for (int j = 0; j < count; j++)
            m->types[j] = args[j].type;
        unit.depth++;
        lower_method(m, NULL);
        unit.depth--;
    }
    /* AUDIT[ORANGE] RUBY-09 (source): recursive method fails if recursive branch precedes base */
    if (!m->result)
        fail("recursive method needs a base return before recursion");
    Value actual[MAX_ARGS + 2];
    int n = 0;
    if (unit.context)
        actual[n++] = value(STR, l->context);
    if (self.type)
        actual[n++] = self;
    for (int j = 0; j < count; j++)
        actual[n++] = args[j];
    Value result = call(l, OP_CORE_CALL, id, m->result, actual, n, n);
    if (l->core && unit.context)
        branch(l, OP_BRNZ, load(l, INT, l->context, WIRE_NONE, 8).w, l->failed);
    return result;
}

static Value self_value(Lower *l) {
    if (!l->method->owner)
        fail("instance variables require an instance method");
    return read_slot(l, *lookup(l, CF_STR_LIT("self")));
}

/* The receiver is evaluated once. The block parameter shadows outer
 * bindings, whereas assignments to existing locals use the outer slots. */
static Value iteration(Lower *l, Expr *x, bool wanted) {
    bool map = IS(x->text, "map");
    bool times = IS(x->text, "times");
    if ((!times && !map && !IS(x->text, "each")) || x->b)
        fail("expected each, map or times with no arguments");
    Expr *block = x->c;
    Expr *source = x->a;
    bool range = source->tag == BINARY && (source->op == DOT2 || source->op == DOT3);
    Value recv = {0}, from = integer(l, 0), limit;
    if (range) {
        if (times)
            fail("times requires an integer");
        if (wanted && !map)
            fail("cannot use a range as a value");
        from = lower_expr(l, source->a);
        limit = lower_expr(l, source->b);
        if (from.type != INT || limit.type != INT)
            fail("expected integer range");
    } else {
        recv = lower_expr(l, source);
        if (times ? recv.type != INT : kind(recv.type) != ARRAY)
            fail("invalid iterator receiver");
        limit = times ? recv : load(l, INT, recv.w, WIRE_NONE, 0);
    }
    bool inclusive = range && source->op == DOT2;
    Value out = {0};
    if (map) {
        Value count = limit;
        if (range) {
            Value empty = compare(l, inclusive ? CC_GT : CC_GE, from, limit);
            Value span = op(l, INT, OP_SUB, limit, from);
            Value fits = compare(l, CC_LO, span, integer(l, INT64_MAX / 8 - 2));
            check(l, op(l, BOOL, OP_OR, empty, fits), "Ruby: range too large");
            if (inclusive)
                span = op(l, INT, OP_ADD, span, integer(l, 1));
            count = choose(l, empty, integer(l, 0), span);
        }
        Value bytes = op(l, INT, OP_MUL, count, integer(l, 8));
        out = allocate(l, op(l, INT, OP_ADD, bytes, integer(l, 8)));
        store(l, out.w, WIRE_NONE, 0, count);
    }
    int prev_count = l->count, prev_stop = l->stop, prev_again = l->again;
    bool prev_map = l->mapping, prev_value = l->iterator_value;
    l->mapping = map;
    l->iterator_value = wanted;
    l->stop = label(l);
    l->again = label(l);
    Local counter = slot(l, INT);
    write_slot(l, counter, from);
    int start = label(l);
    mark(l, start);
    Value i = read_slot(l, counter);
    branch(l, OP_BRZ, compare(l, inclusive ? CC_LE : CC_LT, i, limit).w, l->stop);
    if (block->a) {
        Value v = times || range ? i : load(l, unit.layouts[recv.type].element, recv.w, i.w, 8);
        write_slot(l, *bind(l, block->a->text, v.type), v);
    }
    Value result = body(l, block->b, map);
    if (map) {
        if (result.type == DEAD)
            fail("map needs a block result");
        Value index = range ? op(l, INT, OP_SUB, i, from) : i;
        store(l, out.w, index.w, 8, result);
        out.type = layout(l, ARRAY, NULL, result.type);
    }
    mark(l, l->again);
    i = read_slot(l, counter);
    if (inclusive)
        branch(l, OP_BRNZ, compare(l, CC_EQ, i, limit).w, l->stop);
    write_slot(l, counter, op(l, INT, OP_ADD, i, integer(l, 1)));
    jump(l, start);
    mark(l, l->stop);
    l->count = prev_count;
    l->stop = prev_stop;
    l->again = prev_again;
    l->mapping = prev_map;
    l->iterator_value = prev_value;
    return map ? out : range ? nil(l) : recv;
}

static Value array_sum(Lower *l, Value array) {
    int type = unit.layouts[array.type].element;
    if (type != INT && type != FLOAT)
        fail("sum requires numeric elements");
    Local acc = slot(l, type);
    write_slot(l, acc, constant(l, type, 0));
    ArrayLoop loop = array_begin(l, array);
    write_slot(l, acc, binary(l, '+', read_slot(l, acc), loop.item));
    array_end(l, loop);
    return read_slot(l, acc);
}

/* Convert each element once, then copy into a single output buffer. */
static Value array_join(Lower *l, Value array, Value sep) {
    if (sep.type != STR)
        fail("join expects a string separator");
    Value size = length(l, sep);
    Value n = load(l, INT, array.w, WIRE_NONE, 0);
    Value bytes = op(l, INT, OP_MUL, op(l, INT, OP_ADD, n, integer(l, 1)), integer(l, 8));
    Value parts = allocate(l, bytes);
    parts.type = layout(l, ARRAY, NULL, STR);
    store(l, parts.w, WIRE_NONE, 0, n);
    Local total = slot(l, INT);
    write_slot(l, total, integer(l, 1));
    ArrayLoop loop = array_begin(l, array);
    Value part = to_string(l, loop.item);
    store(l, parts.w, loop.index.w, 8, part);
    Value extra = choose(l, loop.index, size, integer(l, 0));
    Value add = op(l, INT, OP_ADD, length(l, part), extra);
    Value old = read_slot(l, total);
    Value next = op(l, INT, OP_ADD, old, add);
    check(l, compare(l, CC_GE, next, old), "Ruby: joined string too large");
    write_slot(l, total, next);
    array_end(l, loop);

    Value out = allocate(l, read_slot(l, total));
    Local cursor = slot(l, STR);
    write_slot(l, cursor, out);
    loop = array_begin(l, parts);
    Value dst = read_slot(l, cursor);
    Value gap = choose(l, loop.index, size, integer(l, 0));
    external(l, "memcpy", STR, (Value[]){dst, sep, gap}, 3);
    dst = op(l, STR, OP_ADD, dst, gap);
    Value len = length(l, loop.item);
    external(l, "memcpy", STR, (Value[]){dst, loop.item, len}, 3);
    write_slot(l, cursor, op(l, STR, OP_ADD, dst, len));
    array_end(l, loop);
    emit(l, OP_MEM_ST, 0, MEM_U8, read_slot(l, cursor).w, WIRE_NONE, integer(l, 0).w, 0);
    return out;
}

static Value builtin(Lower *l, Value recv, CfStr name) {
    if (IS(name, "nil?"))
        return constant(l, BOOL, recv.type == NIL);
    if (IS(name, "to_s"))
        return to_string(l, recv);
    if (IS(name, "size") || IS(name, "length") || IS(name, "empty?")) {
        Value n;
        if (recv.type == STR)
            n = length(l, recv);
        else if (kind(recv.type) == ARRAY)
            n = load(l, INT, recv.w, WIRE_NONE, 0);
        else if (kind(recv.type) == HASH)
            n = integer(l, unit.layouts[recv.type].count);
        else
            fail("expected a collection or string");
        return IS(name, "empty?") ? compare(l, CC_EQ, n, integer(l, 0)) : n;
    }
    if (kind(recv.type) == ARRAY && IS(name, "sum"))
        return array_sum(l, recv);
    if (recv.type == INT || recv.type == FLOAT) {
        if (IS(name, "abs"))
            /* AUDIT[RED] RUBY-03 (verified): unchecked OP_ABS wraps INT64_MIN (2**63 also wraps) */
            return unary(l, recv.type, recv.type == INT ? OP_ABS : OP_FABS, recv);
        if (IS(name, "to_f"))
            return as_float(l, recv);
        if (IS(name, "to_i"))
            return recv.type == INT ? recv : unary(l, INT, OP_FTOI, recv);
        if (IS(name, "zero?"))
            return compare(l, CC_EQ, recv, constant(l, recv.type, 0));
        if (recv.type == INT && (IS(name, "even?") || IS(name, "odd?")))
            return compare(l, CC_EQ, op(l, INT, OP_AND, recv, integer(l, 1)), integer(l, IS(name, "odd?")));
    }
    fail("unsupported method '%.*s'", CF_STR_FMT(name));
}

static Value application(Lower *l, Expr *x) {
    Value recv = {0};
    Expr *cls = NULL;
    if (x->a && x->a->tag == IDENT && IS(x->text, "new"))
        cls = find_definition(unit.root, CLASS, x->a->text);
    if (x->a && !cls)
        recv = lower_expr(l, x->a);
    Value args[MAX_VALUES];
    int count = 0;
    for (Expr *arg = x->b; arg; arg = arg->next) {
        if (count == MAX_VALUES)
            fail("too many arguments");
        args[count++] = lower_expr(l, arg);
    }
    if (cls) {
        /* AUDIT[ORANGE] RUBY-10 (source): source-order check compares raw char* pointers */
        if (!l->core && cls->text.ptr > unit.current->text.ptr)
            fail("class used before its definition");
        int type = layout(l, CLASS, cls, 0);
        recv = value(type, allocate(l, integer(l, unit.layouts[type].count * 8)).w);
        Expr *init = find_definition(cls, DEF, CF_STR_LIT("initialize"));
        if (init)
            invoke(l, init, recv, args, count);
        else if (count)
            fail("class has no initialize method");
        return recv;
    }
    if (!x->a && l->method->owner)
        recv = self_value(l);
    if (kind(recv.type) == CLASS) {
        Expr *def = find_definition(unit.layouts[recv.type].origin, DEF, x->text);
        if (def) {
            if (IS(def->text, "initialize") || (!x->a && IS(l->method->def->text, "initialize")))
                fail("unsupported method call during initialization");
            return invoke(l, def, recv, args, count);
        }
    }
    if (!x->a) {
        Expr *def = find_definition(unit.root, DEF, x->text);
        if (def) {
            if (!l->core && def->text.ptr > unit.current->text.ptr)
                fail("method used before its definition");
            return invoke(l, def, (Value){0}, args, count);
        }
        if (IS(x->text, "puts") || IS(x->text, "print")) {
            bool newline = IS(x->text, "puts");
            if (!count && newline)
                print_value(l, nil(l), true);
            for (int i = 0; i < count; i++)
                print_value(l, args[i], newline);
            return nil(l);
        }
    } else if (kind(recv.type) == ARRAY && IS(x->text, "join") && count <= 1) {
        return array_join(l, recv, count ? args[0] : string(l, ""));
    } else if (!count) {
        return builtin(l, recv, x->text);
    }
    fail("unknown method '%.*s'", CF_STR_FMT(x->text));
}
