/* Function declarations are top-level. Save a cursor, then skip the
 * balanced body. Only a call creates a native specialization. */
/* AUDIT[ORANGE] LUA-03 (source): uncalled function bodies skipped by keyword counter */
static void declaration(Parser *p) {
    if (p->fn->id || p->blocks != 1)
        fail("nested function declarations are unsupported");
    CfStr s = name(p);
    Definition d = {.name = s};
    need(p, '(', "'('");
    if (!take(p, ')')) {
        do {
            if (d.count == ARGS)
                fail("too many parameters");
            d.params[d.count++] = name(p);
        } while (take(p, ','));
        need(p, ')', "')'");
    }
    d.body = p->c;
    if (!p->core) {
        if (unit.ndefs == FUNCTIONS)
            fail("too many functions");
        if (find_def(s) || lookup(p, s))
            fail("duplicate function name");
        unit.defs[unit.ndefs++] = d;
    }
    int depth = 1;
    while (depth) {
        switch (p->c.tok) {
        case 0:
            fail("missing end for function '%.*s'", CF_STR_FMT(s));
        case IF:
        case DO:
        case FUNCTION:
        case REPEAT:
            depth++;
            break;
        case END:
        case UNTIL:
            depth--;
            break;
        }
        lex(&p->c);
    }
}
static void assignment(Parser *p, bool local) {
    CfStr names[ARGS];
    Value values[ARGS];
    names[0] = name(p);
    if (!local && (p->c.tok == '(' || p->c.tok == '.' || p->c.tok == TEXT)) {
        application(p, names[0], true);
        return;
    }
    if (!local && take(p, '[')) {
        Local *l = lookup(p, names[0]);
        if (!l)
            fail("unknown table");
        Value a = read_local(p, l);
        uint16_t i = index_wire(p, a);
        need(p, '=', "'='");
        Value v = expr(p, 1);
        numeric(p, v);
        emit(p, OP_MEM_ST, FLAG_FLOAT, MEM_AUX(MEM_F64, 3), a.w, i, v.w, 0);
        return;
    }
    int n = 1;
    while (take(p, ',')) {
        if (n == ARGS)
            fail("too many assignment targets");
        names[n++] = name(p);
    }
    need(p, '=', "'='");
    /* LuaJIT exposes bit as a built-in module. Its lexical alias has no
     * runtime representation, even when used from another function. */
    if (local && n == 1 && IS(p->c.text, "require") && !find_def(p->c.text) && !lookup(p, p->c.text)) {
        lex(&p->c);
        bool parens = take(p, '(');
        if (!IS(p->c.text, "\"bit\"") && !IS(p->c.text, "'bit'"))
            fail("only the built-in bit module is supported");
        lex(&p->c);
        if (parens)
            need(p, ')', "')'");
        if (!p->fn->id && p->blocks == 1)
            chunk_binding(p, names[0], val(BIT_MODULE, 0), false);
        else
            bind(p, names[0], BIT_MODULE, 0);
        return;
    }
    for (int i = 0; i < n; i++) {
        if (i)
            need(p, ',', "one value per target");
        values[i] = expr(p, 1);
    }
    for (int i = 0; i < n; i++) {
        Local *l = local ? NULL : lookup(p, names[i]);
        if (!l && !p->fn->id && p->blocks == 1)
            l = chunk_binding(p, names[i], values[i], !local);
        else if (local)
            l = bind(p, names[i], values[i].k, values[i].len);
        if (!l)
            fail("assignment to undeclared local '%.*s'", CF_STR_FMT(names[i]));
        if (!local && !p->core && unit.writes < VARIABLES)
            unit.assigned[unit.writes++] = l->name.ptr;
        write_local(p, l, values[i]);
    }
}
/* A condition consumes truthiness, never the value of an and/or chain.
 * Branch directly and leave parentheses to the ordinary expression parser. */
static void guard(Parser *p, int failed) {
    int passed = -1;
    for (;;) {
        int next = -1;
        uint32_t first = g_cf.node_count;
        Value v = truth(p, expr(p, 3));
        while (take(p, AND)) {
            if (next < 0)
                next = label(p);
            branch(p, OP_BRZ, v.w, next);
            v = truth(p, expr(p, 3));
        }
        if (!take(p, OR)) {
            /* The final conjunction has no alternative. Its earlier false
             * edges can target failure directly and success falls through. */
            if (p->core && next >= 0) {
                for (uint32_t i = first; i < g_cf.node_count; i++) {
                    Node *n = &g_cf.nodes[i];
                    if (n->op == OP_BRZ && n->imm == next)
                        n->imm = failed;
                }
            }
            branch(p, OP_BRZ, v.w, failed);
            if (passed >= 0)
                mark(p, passed);
            return;
        }
        if (passed < 0)
            passed = label(p);
        branch(p, OP_BRNZ, v.w, passed);
        if (next >= 0)
            mark(p, next);
    }
}

static bool conditional(Parser *p) {
    int done = label(p);
    bool returns = true;
    do {
        int next = label(p);
        guard(p, next);
        need(p, THEN, "then");
        bool arm = block(p);
        if (!arm) {
            returns = false;
            jump(p, done);
        }
        mark(p, next);
    } while (take(p, ELSEIF));
    if (take(p, ELSE))
        returns = block(p) && returns;
    else
        returns = false;
    need(p, END, "end");
    mark(p, done);
    return returns;
}
/* AUDIT[ORANGE] LUA-14 (source): raw pointer array without dedup; overflow disables IV reuse */
static bool unmodified(CfStr s) {
    if (unit.writes == VARIABLES)
        return false;
    for (unsigned i = 0; i < unit.writes; i++)
        if (unit.assigned[i] == s.ptr)
            return false;
    return true;
}
/* Limit code growth to short, straight-line inner loops. Replaying a cursor
 * preserves statement order, including loads after potentially aliasing stores. */
static bool small_body(Cursor c, int trips) {
    bool indexed = false;
    for (int cost = 0; cost * trips <= 320; cost++, lex(&c)) {
        switch (c.tok) {
        case END: return indexed;
        case '[': indexed = true; break;
        case NAME: case NUMBER: case ']': case '=': case '+': case '-':
        case '*': case '/': case ';': case ',': break;
        default: return false;
        }
    }
    return false;
}

#include "vector.inc"

static void loop(Parser *p, int t) {
    int prev = p->break_to, start = label(p), done = label(p);
    int count = p->count;
    p->break_to = done;
    if (t == FOR) {
        CfStr s = name(p);
        CfStr item = {0};
        Value first, last, step, array = {0};
        bool explicit_step = false;
        if (take(p, '=')) {
            first = expr(p, 1);
            numeric(p, first);
            need(p, ',', "','");
            last = expr(p, 1);
            numeric(p, last);
            explicit_step = take(p, ',');
            step = explicit_step ? expr(p, 1) : number(p, 1);
            numeric(p, step);
        } else {
            if (take(p, ','))
                item = name(p);
            need(p, IN, "in");
            CfStr iterator = name(p);
            if (!IS(iterator, "ipairs") || lookup(p, iterator) || find_def(iterator))
                fail("expected ipairs over a dense table");
            need(p, '(', "'('");
            array = expr(p, 1);
            if (array.k != ARRAY)
                fail("ipairs expects a dense table");
            need(p, ')', "')'");
            first = step = number(p, 1);
            last = number(p, array.len);
        }
        need(p, DO, "do");
        /* A bounded 1..N loop can walk a table with a zero-based native
         * integer. Only materialize its Lua number when the body uses it. */
        double lo, hi = 0, inc;
        bool bounded = known_number(p, first, &lo) && lo == 1 && known_number(p, step, &inc) &&
                       inc == 1 && known_number(p, last, &hi) && hi >= 0 && hi <= INT32_MAX && (int)hi == hi;
        if (bounded && hi > 0 && hi <= 16 && prev >= 0 && !item.len &&
            !g_cf.cli_no_opt && !(g_cf.cli_flags & CLI_DENSITY) && !CF_DEBUG &&
            unmodified(s) && small_body(p->c, (int)hi)) {
            Cursor body = p->c;
            Local *var = bind(p, s, NUM, 0);
            for (int n = 1; n <= (int)hi; n++) {
                p->c = body;
                var->iteration = n;
                var->limit = (unsigned)hi;
                write_local(p, var, number(p, n));
                unsigned first_node = g_cf.node_count;
                block(p);
                need(p, END, "end");
                if (n == 1 && vector_table(p, var, body, first_node)) break;
            }
            p->break_to = prev;
            p->count = count;
            return;
        }
        Kind kind = bounded ? INT : NUM;
        Local counter = {.k = kind, .slot = slot(p, kind)};
        write_local(p, &counter, bounded ? integer(p, 0) : first);
        Local *var = bind(p, s, NUM, 0);
        bool latch = bounded && hi > 0 && !g_cf.cli_no_opt && !CF_DEBUG;
        mark(p, start);
        Value i = read_local(p, &counter);
        if (bounded) {
            if (!latch)
                branch(p, OP_BRZ, cmp(p, CC_LT, i, integer(p, (int)hi)).w, done);
            write_local(p, var, to_num(p, op(p, INT, OP_ADD, i.w, integer(p, 1).w)));
            if (unmodified(s)) {
                var->index = counter.slot;
                var->limit = (unsigned)hi;
            }
        } else {
            Value test = cmp(p, CC_LE, i, last);
            /* AUDIT[RED] LUA-07 (verified): step==0 uses CC_GT instead of CC_GE, skipping loop */
            if (explicit_step) {
                Value positive = cmp(p, CC_GT, step, number(p, 0));
                Value descending = cmp(p, CC_GE, i, last);
                test = val(BOOL, emit(p, OP_MUX, FLAG_PURE | FLAG_BOOL, 0, test.w, descending.w, positive.w, 0));
            }
            branch(p, OP_BRZ, test.w, done);
            write_local(p, var, i);
        }
        if (item.len) {
            /* The loop guard proves this zero-based offset is in range. */
            Value idx = bounded ? i : op(p, INT, OP_SUB, to_int(p, i).w, integer(p, 1).w);
            Value v = val(NUM, node(p, OP_MEM_LD, FLAG_FLOAT, MEM_AUX(MEM_F64, 3), array.w, idx.w, 0));
            write_local(p, bind(p, item, NUM, 0), v);
        }
        block(p);
        need(p, END, "end");
        /* Nested blocks can reload the counter slot. Keep it unchanged
         * until the final use of the current iteration's index. */
        Value delta = bounded ? integer(p, 1) : step;
        Value next = op(p, kind, bounded ? OP_ADD : OP_FADD, read_local(p, &counter).w, delta.w);
        write_local(p, &counter, next);
        if (latch)
            branch(p, OP_BRNZ, cmp(p, CC_LT, next, integer(p, (int)hi)).w, start);
        else
            jump(p, start);
    } else if (t == WHILE) {
        mark(p, start);
        guard(p, done);
        need(p, DO, "do");
        block(p);
        need(p, END, "end");
        jump(p, start);
    } else {
        mark(p, start);
        block(p);
        need(p, UNTIL, "until");
        guard(p, start);
    }
    mark(p, done);
    p->break_to = prev;
    p->count = count;
}
static bool terminator(int t) { return !t || t == END || t == ELSE || t == ELSEIF || t == UNTIL; }
static void ret(Parser *p, Value v) {
    if (!p->fn->id)
        v = integer(p, 0); /* A script return value is not a process exit code. */
    else {
        if (v.k == ARRAY)
            fail("stack table cannot escape");
        if (p->fn->result && v.k != p->fn->result)
            fail("inconsistent return types");
        p->fn->result = v.k;
    }
    if (p->core && p->fn->memo)
        memo_save(p, v);
    node(p, OP_RET, flags(v.k), 0, v.w, WIRE_NONE, 0);
}
static bool block(Parser *p) {
    if (++p->blocks > MAX_DEPTH)
        fail("block nesting too deep");
    int count = p->count;
    bool returns = false;
    while (!terminator(p->c.tok)) {
        if (take(p, ';'))
            continue;
        if (p->core && CF_DEBUG)
            cf_debug_location(g_cf.diagnostic_file, p->c.line);
        bool local = take(p, LOCAL);
        if (take(p, FUNCTION)) {
            declaration(p);
            continue;
        }
        int t = p->c.tok;
        if (local || t == NAME)
            assignment(p, local);
        else if (take(p, IF))
            returns = conditional(p) || returns;
        else if (take(p, WHILE) || take(p, FOR) || take(p, REPEAT))
            loop(p, t);
        else if (take(p, DO)) {
            returns = block(p) || returns;
            need(p, END, "end");
        } else if (take(p, BREAK)) {
            if (p->break_to < 0)
                fail("break outside loop");
            jump(p, p->break_to);
        } else if (take(p, RETURN)) {
            unsigned before = p->fn->self_calls;
            Value v = terminator(p->c.tok) || p->c.tok == ';' ? constant(p, NIL, 0) : expr(p, 1);
            /* Separate tail calls in distinct arms need no cache. */
            if (p->fn->self_calls - before >= 2)
                p->fn->branching = true;
            ret(p, v);
            returns = true;
            take(p, ';');
            if (!terminator(p->c.tok))
                fail("expected end of block after return");
        } else
            fail("unexpected token '%.*s'", CF_STR_FMT(p->c.text));
    }
    if (p->c.tok != UNTIL)
        p->count = count;
    p->blocks--;
    return returns;
}
