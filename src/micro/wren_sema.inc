/* MicroWren static semantic pass and type inference.  Included by micro_wren.c. */

static const char *w_type_name(WType t) {
    switch (t.kind) {
        case WT_UNKNOWN: return "<unknown>";
        case WT_VOID: return "void";
        case WT_INT: return "int";
        case WT_DOUBLE: return "double";
        case WT_BOOL: return "bool";
        case WT_STRING: return "string";
        case WT_CLASS: return t.cls ? t.cls->name : "<class>";
        default: return "?";
    }
}

static bool w_is_numeric(WType t) {
    return t.kind == WT_INT || t.kind == WT_DOUBLE;
}

static bool w_type_equal(WType a, WType b) {
    if (a.kind != b.kind) return false;
    if (a.kind == WT_CLASS) return a.cls == b.cls;
    return true;
}

static WType w_join_value(WType a, WType b, int line, int col,
                          const char *what) {
    if (a.kind == WT_UNKNOWN) return b;
    if (b.kind == WT_UNKNOWN) return a;
    if (w_type_equal(a, b)) return a;
    /* Numeric ordering is monotone: integer evidence may later widen to
     * double, but a double never narrows to an integer. */
    if (a.kind == WT_INT && b.kind == WT_DOUBLE) return b;
    if (a.kind == WT_DOUBLE && b.kind == WT_INT) return a;
    w_error(line, col, "type mismatch for %s: %s vs %s", what,
            w_type_name(a), w_type_name(b));
}

static void w_join_type(WSema *s, WType *slot, WType incoming,
                        int line, int col, const char *what) {
    if (incoming.kind == WT_UNKNOWN) return;
    WType before = *slot;
    WType merged = w_join_value(before, incoming, line, col, what);
    if (!w_type_equal(before, merged)) {
        *slot = merged;
        s->changed = true;
    }
}

static WLocal *w_scope_find(WSema *s, const char *name) {
    for (WScope *sc = s->scope; sc; sc = sc->parent) {
        for (int i = sc->n - 1; i >= 0; i--) {
            if (strcmp(sc->locals[i]->name, name) == 0) return sc->locals[i];
        }
    }
    return NULL;
}

static void w_scope_push(WSema *s) {
    WScope *sc = (WScope *)w_alloc(s->arena, sizeof(*sc));
    sc->parent = s->scope;
    s->scope = sc;
}

static void w_scope_pop(WSema *s) {
    if (s->scope) s->scope = s->scope->parent;
}

static void w_scope_declare(WSema *s, WLocal *local) {
    WScope *sc = s->scope;
    if (!sc) w_error(local->line, local->col, "internal error: no local scope");
    for (int i = 0; i < sc->n; i++) {
        if (strcmp(sc->locals[i]->name, local->name) == 0)
            w_error(local->line, local->col, "'%s' is already declared in this scope",
                    local->name);
    }
    if (sc->n == sc->cap) {
        int ncap = sc->cap ? sc->cap * 2 : 8;
        sc->locals = (WLocal **)w_array_grow(s->arena, sc->locals,
                                             (size_t)sc->n, (size_t)ncap,
                                             sizeof(*sc->locals));
        sc->cap = ncap;
    }
    sc->locals[sc->n++] = local;
}

static WClass *w_find_class(WProgram *p, const char *name) {
    for (int i = 0; i < p->nclasses; i++) {
        if (strcmp(p->classes[i]->name, name) == 0) return p->classes[i];
    }
    return NULL;
}

static WField *w_find_field(WClass *c, const char *name) {
    for (int i = 0; i < c->nfields; i++) {
        if (strcmp(c->fields[i].name, name) == 0) return &c->fields[i];
    }
    return NULL;
}

static WMethod *w_find_method(WClass *c, const char *name, WMethodKind kind,
                              int nparams, bool want_static, bool have_static_filter) {
    for (int i = 0; i < c->nmethods; i++) {
        WMethod *m = &c->methods[i];
        if (m->kind != kind || strcmp(m->name, name) != 0) continue;
        if (kind == WM_GETTER) {
            if (have_static_filter && m->is_static != want_static) continue;
            return m;
        }
        if (m->nparams != nparams) continue;
        if (have_static_filter && kind == WM_METHOD && m->is_static != want_static)
            continue;
        return m;
    }
    return NULL;
}

static void w_add_field(WSema *s, WClass *c, const char *name, int line, int col) {
    if (w_find_field(c, name)) return;
    if (c->nfields == c->capfields) {
        int ncap = c->capfields ? c->capfields * 2 : 8;
        c->fields = (WField *)w_array_grow(s->arena, c->fields,
                                           (size_t)c->nfields, (size_t)ncap,
                                           sizeof(*c->fields));
        c->capfields = ncap;
    }
    WField *f = &c->fields[c->nfields++];
    memset(f, 0, sizeof(*f));
    f->name = w_strdup(s->arena, name);
    f->type = w_type_unknown();
    f->line = line;
    f->col = col;
}

static void w_collect_expr(WSema *s, WClass *c, WExpr *e);
static void w_collect_stmt(WSema *s, WClass *c, WStmt *st);

static void w_collect_expr(WSema *s, WClass *c, WExpr *e) {
    if (!e) return;
    switch (e->kind) {
        case WE_FIELD:
            w_add_field(s, c, e->as.name, e->line, e->col);
            break;
        case WE_ASSIGN:
        case WE_COMPOUND:
            w_collect_expr(s, c, e->as.assign.target);
            w_collect_expr(s, c, e->as.assign.value);
            break;
        case WE_BINARY:
            w_collect_expr(s, c, e->as.binary.left);
            w_collect_expr(s, c, e->as.binary.right);
            break;
        case WE_UNARY:
            w_collect_expr(s, c, e->as.unary.operand);
            break;
        case WE_TERNARY:
            w_collect_expr(s, c, e->as.ternary.cond);
            w_collect_expr(s, c, e->as.ternary.then_e);
            w_collect_expr(s, c, e->as.ternary.else_e);
            break;
        case WE_MEMBER:
            w_collect_expr(s, c, e->as.member.obj);
            break;
        case WE_CALL: {
            w_collect_expr(s, c, e->as.call.callee);
            for (int i = 0; i < e->as.call.nargs; i++)
                w_collect_expr(s, c, e->as.call.args[i]);
            break;
        }
        default:
            break;
    }
}

static void w_collect_stmt(WSema *s, WClass *c, WStmt *st) {
    if (!st) return;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                w_collect_stmt(s, c, st->as.block.items[i]);
            break;
        case WS_VAR:
            w_collect_expr(s, c, st->as.var.init);
            break;
        case WS_EXPR:
            w_collect_expr(s, c, st->as.expr.expr);
            break;
        case WS_IF:
            w_collect_expr(s, c, st->as.ifs.cond);
            w_collect_stmt(s, c, st->as.ifs.then_s);
            w_collect_stmt(s, c, st->as.ifs.else_s);
            break;
        case WS_WHILE:
            w_collect_expr(s, c, st->as.whiles.cond);
            w_collect_stmt(s, c, st->as.whiles.body);
            break;
        case WS_FOR:
            w_collect_expr(s, c, st->as.fors.start);
            w_collect_expr(s, c, st->as.fors.end);
            w_collect_stmt(s, c, st->as.fors.body);
            break;
        case WS_RETURN:
            w_collect_expr(s, c, st->as.ret);
            break;
        default:
            break;
    }
}

static void w_validate_program(WSema *s) {
    WProgram *p = s->program;
    for (int i = 0; i < p->nclasses; i++) {
        WClass *c = p->classes[i];
        if (strcmp(c->name, "System") == 0)
            w_error(c->line, c->col, "class name 'System' is reserved");
        for (int j = 0; j < i; j++) {
            if (strcmp(p->classes[j]->name, c->name) == 0)
                w_error(c->line, c->col, "duplicate class '%s'", c->name);
        }
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            if (m->kind == WM_CTOR) m->ret = w_type_class(c);
            for (int k = 0; k < j; k++) {
                WMethod *o = &c->methods[k];
                if (o->kind == m->kind && strcmp(o->name, m->name) == 0 &&
                    (m->kind == WM_GETTER || o->nparams == m->nparams)) {
                    w_error(m->line, m->col,
                            "duplicate %s '%s' with the same arity in class '%s'",
                            m->kind == WM_CTOR ? "constructor" :
                            m->kind == WM_GETTER ? "getter" : "method",
                            m->name, c->name);
                }
            }
            s->current_class = c;
            if (m->kind == WM_GETTER) {
                w_collect_expr(s, c, m->getter_expr);
            } else {
                /* Parameters are globals of the method body, not fields. */
                w_collect_stmt(s, c, m->body);
            }
        }
    }
    /* Field occurrences in methods have been collected.  Check that no
     * top-level statement touches a private field. */
    s->current_class = NULL;
}

static WType w_analyze_expr(WSema *s, WExpr *e);
static WType w_analyze_lvalue(WSema *s, WExpr *e);

static void w_constrain_expr(WSema *s, WExpr *e, WType want, int line, int col) {
    if (!e || want.kind == WT_UNKNOWN) return;
    switch (e->kind) {
        case WE_VAR:
            if (e->local) w_join_type(s, &e->local->type, want, line, col, "variable");
            else if (e->method) w_join_type(s, &e->method->ret, want, line, col, "getter");
            break;
        case WE_FIELD:
            if (e->field) w_join_type(s, &e->field->type, want, line, col, "field");
            break;
        case WE_MEMBER:
        case WE_CALL:
            if (e->method) w_join_type(s, &e->method->ret, want, line, col, "method result");
            break;
        case WE_TERNARY:
            w_constrain_expr(s, e->as.ternary.then_e, want, line, col);
            w_constrain_expr(s, e->as.ternary.else_e, want, line, col);
            break;
        default:
            break;
    }
}

static WType w_finish_expr(WSema *s, WExpr *e, WType t) {
    if (t.kind != WT_UNKNOWN)
        w_join_type(s, &e->type, t, e->line, e->col, "expression");
    if (s->strict && e->type.kind == WT_UNKNOWN)
        w_error(e->line, e->col, "cannot infer the type of this expression");
    return e->type;
}

static bool w_is_numeric_op(WBinOp op) {
    return op == WB_ADD || op == WB_SUB || op == WB_MUL ||
           op == WB_DIV || op == WB_MOD;
}

static bool w_is_int_only_op(WBinOp op) {
    return op == WB_MOD || op == WB_BITAND || op == WB_BITOR ||
           op == WB_BITXOR || op == WB_SHL || op == WB_SHR;
}

static WType w_numeric_join(WSema *s, WType a, WType b, int line, int col,
                            const char *what) {
    (void)s;
    if (a.kind != WT_UNKNOWN && !w_is_numeric(a))
        w_error(line, col, "%s requires a number, got %s", what, w_type_name(a));
    if (b.kind != WT_UNKNOWN && !w_is_numeric(b))
        w_error(line, col, "%s requires a number, got %s", what, w_type_name(b));
    if (a.kind == WT_UNKNOWN) return b;
    if (b.kind == WT_UNKNOWN) return a;
    if (a.kind == WT_DOUBLE || b.kind == WT_DOUBLE) return w_type_basic(WT_DOUBLE);
    return w_type_basic(WT_INT);
}

/* Binary typing and bidirectional constraints.  The expression nodes are
 * optional: compound assignments pass NULL when they only need the result
 * rule for their target and right-hand side. */
static WType w_binary_type(WSema *s, WBinOp op, WType lt, WType rt,
                           WExpr *le, WExpr *re, int line, int col) {
    if (op == WB_AND || op == WB_OR) {
        if (lt.kind != WT_UNKNOWN && lt.kind != WT_BOOL)
            w_error(line, col, "logical operators require Bool operands");
        if (rt.kind != WT_UNKNOWN && rt.kind != WT_BOOL)
            w_error(line, col, "logical operators require Bool operands");
        if (le) w_constrain_expr(s, le, w_type_basic(WT_BOOL), line, col);
        if (re) w_constrain_expr(s, re, w_type_basic(WT_BOOL), line, col);
        return w_type_basic(WT_BOOL);
    }
    if (op == WB_EQ || op == WB_NE) {
        if (lt.kind == WT_UNKNOWN && rt.kind != WT_UNKNOWN) {
            w_constrain_expr(s, le, rt, line, col);
            lt = rt;
        } else if (rt.kind == WT_UNKNOWN && lt.kind != WT_UNKNOWN) {
            w_constrain_expr(s, re, lt, line, col);
            rt = lt;
        }
        if (lt.kind != WT_UNKNOWN && rt.kind != WT_UNKNOWN) {
            bool ok = w_type_equal(lt, rt) ||
                      (w_is_numeric(lt) && w_is_numeric(rt));
            if (!ok)
                w_error(line, col, "cannot compare %s and %s",
                        w_type_name(lt), w_type_name(rt));
            if (lt.kind == WT_CLASS || rt.kind == WT_CLASS)
                w_error(line, col,
                        "object equality is outside MicroWren v1 (compare fields explicitly)");
        }
        return w_type_basic(WT_BOOL);
    }
    if (op == WB_LT || op == WB_LE || op == WB_GT || op == WB_GE) {
        if (lt.kind == WT_UNKNOWN && rt.kind != WT_UNKNOWN) {
            if (!w_is_numeric(rt))
                w_error(line, col, "ordered comparison requires numbers");
            w_constrain_expr(s, le, rt, line, col);
            lt = rt;
        } else if (rt.kind == WT_UNKNOWN && lt.kind != WT_UNKNOWN) {
            if (!w_is_numeric(lt))
                w_error(line, col, "ordered comparison requires numbers");
            w_constrain_expr(s, re, lt, line, col);
            rt = lt;
        }
        (void)w_numeric_join(s, lt, rt, line, col, "comparison");
        return w_type_basic(WT_BOOL);
    }
    if (op == WB_RANGE || op == WB_RANGE_EXCL)
        w_error(line, col, "range values are only valid directly in a for loop");
    if (w_is_int_only_op(op)) {
        if (lt.kind != WT_UNKNOWN && lt.kind != WT_INT)
            w_error(line, col, "operator requires integer operands, got %s",
                    w_type_name(lt));
        if (rt.kind != WT_UNKNOWN && rt.kind != WT_INT)
            w_error(line, col, "operator requires integer operands, got %s",
                    w_type_name(rt));
        if (le) w_constrain_expr(s, le, w_type_basic(WT_INT), line, col);
        if (re) w_constrain_expr(s, re, w_type_basic(WT_INT), line, col);
        return w_type_basic(WT_INT);
    }
    if (w_is_numeric_op(op)) {
        if (op == WB_ADD &&
            (lt.kind == WT_STRING || rt.kind == WT_STRING))
            w_error(line, col, "string concatenation with '+' is outside MicroWren v1");
        if (lt.kind == WT_UNKNOWN && rt.kind != WT_UNKNOWN) {
            w_constrain_expr(s, le, rt, line, col);
            lt = rt;
        } else if (rt.kind == WT_UNKNOWN && lt.kind != WT_UNKNOWN) {
            w_constrain_expr(s, re, lt, line, col);
            rt = lt;
        }
        return w_numeric_join(s, lt, rt, line, col, "arithmetic operator");
    }
    return w_type_unknown();
}

static bool w_is_lvalue_receiver(WExpr *e) {
    if (!e) return false;
    if (e->kind == WE_THIS) return true;
    if (e->kind == WE_VAR && e->local) return true;
    return false;
}

static WType w_analyze_var(WSema *s, WExpr *e) {
    WLocal *l = w_scope_find(s, e->as.name);
    if (l) {
        e->local = l;
        e->method = NULL;
        e->class_ref = NULL;
        return l->type;
    }
    if (w_find_class(s->program, e->as.name)) {
        w_error(e->line, e->col,
                "class '%s' can only be used as the receiver of a static call or constructor",
                e->as.name);
    }
    if (s->current_class) {
        WMethod *m = w_find_method(s->current_class, e->as.name, WM_GETTER,
                                   0, false, true);
        if (m) {
            if (s->current_method && s->current_method->is_static)
                w_error(e->line, e->col,
                        "getter '%s' needs an instance; static methods have no 'this'",
                        e->as.name);
            e->method = m;
            e->call_kind = WCALL_INSTANCE;
            e->receiver = NULL;
            return m->ret;
        }
        WMethod *meth = w_find_method(s->current_class, e->as.name, WM_METHOD,
                                      0, false, true);
        if (meth)
            w_error(e->line, e->col,
                    "method '%s' must be called with parentheses", e->as.name);
    }
    w_error(e->line, e->col, "unknown variable '%s'", e->as.name);
}

static WType w_analyze_field(WSema *s, WExpr *e) {
    if (!s->current_class)
        w_error(e->line, e->col,
                "field '%s' is only available inside a class method", e->as.name);
    if (s->current_method && s->current_method->is_static)
        w_error(e->line, e->col,
                "fields cannot be used in static methods");
    WField *f = w_find_field(s->current_class, e->as.name);
    if (!f)
        w_error(e->line, e->col, "unknown field '%s'", e->as.name);
    e->field = f;
    return f->type;
}

static WType w_analyze_member(WSema *s, WExpr *e) {
    WExpr *obj = e->as.member.obj;
    const char *name = e->as.member.name;
    if (name[0] == '_')
        w_error(e->line, e->col, "field '%s' is private to its class", name);

    /* Static getter on a class name, unless a local shadows the class. */
    if (obj->kind == WE_VAR && !w_scope_find(s, obj->as.name)) {
        WClass *c = w_find_class(s->program, obj->as.name);
        if (c) {
            WMethod *m = w_find_method(c, name, WM_GETTER, 0, true, true);
            if (!m)
                w_error(e->line, e->col,
                        "class '%s' has no static getter '%s'", c->name, name);
            e->method = m;
            e->class_ref = c;
            e->receiver = NULL;
            e->call_kind = WCALL_STATIC;
            return m->ret;
        }
    }

    WType ot = w_analyze_expr(s, obj);
    if (ot.kind == WT_UNKNOWN) return w_type_unknown();
    if (ot.kind != WT_CLASS)
        w_error(e->line, e->col,
                "property '%s' is outside MicroWren v1 for %s values (only class getters are supported)",
                name, w_type_name(ot));
    WMethod *m = w_find_method(ot.cls, name, WM_GETTER, 0, false, true);
    if (!m) {
        if (w_find_method(ot.cls, name, WM_METHOD, 0, false, true))
            w_error(e->line, e->col,
                    "'%s.%s' is a method; call it with '()'", ot.cls->name, name);
        w_error(e->line, e->col, "class '%s' has no getter '%s'", ot.cls->name, name);
    }
    if (!w_is_lvalue_receiver(obj))
        w_error(e->line, e->col,
                "MicroWren v1 only supports getters on named values (store the object in a var first)");
    e->method = m;
    e->receiver = obj;
    e->call_kind = WCALL_INSTANCE;
    return m->ret;
}

static void w_analyze_args(WSema *s, WExpr *call, WMethod *m, WExpr *receiver,
                           WClass *call_cls, WCallKind kind) {
    if (call->as.call.nargs != m->nparams)
        w_error(call->line, call->col, "internal arity mismatch");
    for (int i = 0; i < call->as.call.nargs; i++) {
        WExpr *arg = call->as.call.args[i];
        WLocal *p = m->params[i].local;
        if (p->type.kind != WT_UNKNOWN)
            w_constrain_expr(s, arg, p->type, call->line, call->col);
        WType at = w_analyze_expr(s, arg);
        w_join_type(s, &p->type, at, call->line, call->col, "method argument");
        if (p->type.kind != WT_UNKNOWN) w_constrain_expr(s, arg, p->type, call->line, call->col);
        if (at.kind == WT_UNKNOWN && p->type.kind != WT_UNKNOWN) {
            at = w_analyze_expr(s, arg);
            w_join_type(s, &p->type, at, call->line, call->col, "method argument");
        }
    }
    call->method = m;
    call->receiver = receiver;
    call->class_ref = call_cls;
    call->call_kind = kind;
}

static WType w_analyze_call(WSema *s, WExpr *e) {
    WExpr *callee = e->as.call.callee;
    int argc = e->as.call.nargs;

    if (callee->kind == WE_VAR) {
        if (w_scope_find(s, callee->as.name))
            w_error(e->line, e->col,
                    "calling local '%s' is outside MicroWren v1 (no function values)",
                    callee->as.name);
        if (!s->current_class)
            w_error(e->line, e->col, "unknown function '%s'", callee->as.name);
        WMethod *m = w_find_method(s->current_class, callee->as.name, WM_METHOD,
                                   argc, false, true);
        if (!m && s->current_method && s->current_method->is_static)
            m = w_find_method(s->current_class, callee->as.name, WM_METHOD,
                              argc, true, true);
        if (!m)
            w_error(e->line, e->col,
                    "class '%s' has no method '%s' taking %d argument%s",
                    s->current_class->name, callee->as.name, argc,
                    argc == 1 ? "" : "s");
        if (s->current_method && s->current_method->is_static && !m->is_static)
            w_error(e->line, e->col,
                    "instance method '%s' cannot be called from a static method",
                    callee->as.name);
        WCallKind kind = m->is_static ? WCALL_STATIC : WCALL_INSTANCE;
        WExpr *recv = m->is_static ? NULL : NULL; /* NULL receiver means implicit self */
        w_analyze_args(s, e, m, recv, s->current_class, kind);
        return m->ret;
    }

    if (callee->kind != WE_MEMBER)
        w_error(e->line, e->col, "only named methods and constructors can be called");

    WExpr *obj = callee->as.member.obj;
    const char *name = callee->as.member.name;
    if (name[0] == '_')
        w_error(e->line, e->col, "field '%s' is private to its class", name);

    /* System.print / System.write are compiler intrinsics. */
    if (obj->kind == WE_VAR && strcmp(obj->as.name, "System") == 0 &&
        !w_scope_find(s, obj->as.name)) {
        bool is_print = strcmp(name, "print") == 0;
        bool is_write = strcmp(name, "write") == 0;
        if (!is_print && !is_write)
            w_error(e->line, e->col, "System.%s is outside MicroWren v1", name);
        if (argc > 1)
            w_error(e->line, e->col, "System.%s takes at most one argument", name);
        if (argc == 1) {
            WType at = w_analyze_expr(s, e->as.call.args[0]);
            if (at.kind != WT_UNKNOWN && at.kind != WT_INT &&
                at.kind != WT_DOUBLE && at.kind != WT_BOOL &&
                at.kind != WT_STRING)
                w_error(e->line, e->col,
                        "System.%s cannot print %s in MicroWren v1",
                        name, w_type_name(at));
        }
        e->call_kind = is_print ? WCALL_PRINT : WCALL_WRITE;
        e->method = NULL;
        e->receiver = obj;
        return w_type_basic(WT_VOID);
    }

    /* Static call or constructor on a class name. */
    if (obj->kind == WE_VAR && !w_scope_find(s, obj->as.name)) {
        WClass *c = w_find_class(s->program, obj->as.name);
        if (c) {
            WMethod *ctor = w_find_method(c, name, WM_CTOR, argc, false, false);
            if (ctor) {
                w_analyze_args(s, e, ctor, NULL, c, WCALL_CTOR);
                return w_type_class(c);
            }
            WMethod *sm = w_find_method(c, name, WM_METHOD, argc, true, true);
            if (sm) {
                w_analyze_args(s, e, sm, NULL, c, WCALL_STATIC);
                return sm->ret;
            }
            w_error(e->line, e->col,
                    "class '%s' has no static method or constructor '%s' taking %d argument%s",
                    c->name, name, argc, argc == 1 ? "" : "s");
        }
    }

    WType ot = w_analyze_expr(s, obj);
    if (ot.kind == WT_UNKNOWN) {
        /* The receiver may acquire a class type on a later pass. */
        for (int i = 0; i < argc; i++) (void)w_analyze_expr(s, e->as.call.args[i]);
        return w_type_unknown();
    }
    if (ot.kind != WT_CLASS)
        w_error(e->line, e->col,
                "method calls on %s values are outside MicroWren v1", w_type_name(ot));
    WMethod *m = w_find_method(ot.cls, name, WM_METHOD, argc, false, true);
    if (!m) {
        if (argc == 0 && w_find_method(ot.cls, name, WM_GETTER, 0, false, true))
            w_error(e->line, e->col,
                    "'%s.%s' is a getter, not a method: remove '()'",
                    ot.cls->name, name);
        w_error(e->line, e->col,
                "class '%s' has no method '%s' taking %d argument%s",
                ot.cls->name, name, argc, argc == 1 ? "" : "s");
    }
    if (!w_is_lvalue_receiver(obj))
        w_error(e->line, e->col,
                "MicroWren v1 only supports calling methods on named values (store the object in a var first)");
    w_analyze_args(s, e, m, obj, ot.cls, WCALL_INSTANCE);
    return m->ret;
}

static WType w_analyze_expr(WSema *s, WExpr *e) {
    WType t = w_type_unknown();
    switch (e->kind) {
        case WE_INT:
            t = w_type_basic(WT_INT);
            break;
        case WE_FLOAT:
            t = w_type_basic(WT_DOUBLE);
            break;
        case WE_BOOL:
            t = w_type_basic(WT_BOOL);
            break;
        case WE_STRING:
            t = w_type_basic(WT_STRING);
            break;
        case WE_NULL:
            w_error(e->line, e->col,
                    "'null' is outside MicroWren v1; fields start at zero and classes are values");
        case WE_THIS:
            if (!s->current_class || !s->current_method)
                w_error(e->line, e->col, "'this' is only available inside an instance method");
            if (s->current_method->is_static)
                w_error(e->line, e->col, "'this' is not available in a static method");
            t = w_type_class(s->current_class);
            break;
        case WE_VAR:
            t = w_analyze_var(s, e);
            break;
        case WE_FIELD:
            t = w_analyze_field(s, e);
            break;
        case WE_ASSIGN:
        case WE_COMPOUND: {
            WExpr *target = e->as.assign.target;
            WType lt = w_analyze_lvalue(s, target);
            WType rt = w_type_unknown();
            if (e->kind == WE_COMPOUND) {
                WExpr *rhs = e->as.assign.value;
                if (lt.kind != WT_UNKNOWN)
                    w_constrain_expr(s, rhs, lt, e->line, e->col);
                rt = w_analyze_expr(s, rhs);
                WType result = w_binary_type(s, e->as.assign.op, lt, rt,
                                             target, rhs, e->line, e->col);
                if (result.kind != WT_UNKNOWN) {
                    w_constrain_expr(s, target, result, e->line, e->col);
                    lt = w_analyze_lvalue(s, target);
                }
                t = lt;
            } else {
                WExpr *rhs = e->as.assign.value;
                if (lt.kind != WT_UNKNOWN)
                    w_constrain_expr(s, rhs, lt, e->line, e->col);
                rt = w_analyze_expr(s, rhs);
                if (lt.kind == WT_UNKNOWN && rt.kind != WT_UNKNOWN) {
                    w_constrain_expr(s, target, rt, e->line, e->col);
                    lt = w_analyze_lvalue(s, target);
                } else if (rt.kind == WT_UNKNOWN && lt.kind != WT_UNKNOWN) {
                    w_constrain_expr(s, rhs, lt, e->line, e->col);
                    rt = w_analyze_expr(s, rhs);
                }
                if (lt.kind != WT_UNKNOWN && rt.kind != WT_UNKNOWN) {
                    if (lt.kind == WT_VOID || rt.kind == WT_VOID)
                        w_error(e->line, e->col, "cannot assign a void value");
                    WType result = w_join_value(lt, rt, e->line, e->col, "assignment");
                    w_constrain_expr(s, target, result, e->line, e->col);
                    lt = w_analyze_lvalue(s, target);
                }
                t = lt.kind != WT_UNKNOWN ? lt : rt;
            }
            break;
        }
        case WE_BINARY: {
            WBinOp op = e->as.binary.op;
            WExpr *l = e->as.binary.left, *r = e->as.binary.right;
            WType lt = w_analyze_expr(s, l);
            WType rt = w_analyze_expr(s, r);
            /* Propagate the side that is already known into an unknown side. */
            if (lt.kind == WT_UNKNOWN && rt.kind != WT_UNKNOWN && op != WB_AND && op != WB_OR)
                w_constrain_expr(s, l, rt, e->line, e->col);
            if (rt.kind == WT_UNKNOWN && lt.kind != WT_UNKNOWN && op != WB_AND && op != WB_OR)
                w_constrain_expr(s, r, lt, e->line, e->col);
            t = w_binary_type(s, op, lt, rt, l, r, e->line, e->col);
            if (lt.kind == WT_UNKNOWN && t.kind != WT_UNKNOWN && op != WB_AND && op != WB_OR) {
                l->type = t;
                lt = t;
            }
            if (rt.kind == WT_UNKNOWN && t.kind != WT_UNKNOWN && op != WB_AND && op != WB_OR) {
                r->type = t;
                rt = t;
            }
            (void)lt; (void)rt;
            break;
        }
        case WE_UNARY: {
            WType ot = w_analyze_expr(s, e->as.unary.operand);
            if (e->as.unary.op == WU_NOT) {
                if (ot.kind != WT_UNKNOWN && ot.kind != WT_BOOL)
                    w_error(e->line, e->col, "'!' requires a Bool operand");
                w_constrain_expr(s, e->as.unary.operand, w_type_basic(WT_BOOL), e->line, e->col);
                t = w_type_basic(WT_BOOL);
            } else if (e->as.unary.op == WU_BITNOT) {
                if (ot.kind != WT_UNKNOWN && ot.kind != WT_INT)
                    w_error(e->line, e->col, "'~' requires an integer operand");
                w_constrain_expr(s, e->as.unary.operand, w_type_basic(WT_INT), e->line, e->col);
                t = w_type_basic(WT_INT);
            } else {
                if (ot.kind == WT_UNKNOWN) {
                    t = w_type_unknown();
                } else if (!w_is_numeric(ot)) {
                    w_error(e->line, e->col, "unary '-' requires a number, got %s",
                            w_type_name(ot));
                } else {
                    t = ot;
                }
            }
            break;
        }
        case WE_TERNARY: {
            WType ct = w_analyze_expr(s, e->as.ternary.cond);
            if (ct.kind != WT_UNKNOWN && ct.kind != WT_BOOL)
                w_error(e->line, e->col, "conditional expression requires a Bool condition");
            w_constrain_expr(s, e->as.ternary.cond, w_type_basic(WT_BOOL), e->line, e->col);
            WType at = w_analyze_expr(s, e->as.ternary.then_e);
            WType bt = w_analyze_expr(s, e->as.ternary.else_e);
            if (at.kind == WT_UNKNOWN && bt.kind != WT_UNKNOWN) {
                w_constrain_expr(s, e->as.ternary.then_e, bt, e->line, e->col);
                at = bt;
            }
            if (bt.kind == WT_UNKNOWN && at.kind != WT_UNKNOWN) {
                w_constrain_expr(s, e->as.ternary.else_e, at, e->line, e->col);
                bt = at;
            }
            if (at.kind != WT_UNKNOWN && bt.kind != WT_UNKNOWN) {
                WType result = w_join_value(at, bt, e->line, e->col,
                                            "conditional branches");
                w_constrain_expr(s, e->as.ternary.then_e, result, e->line, e->col);
                w_constrain_expr(s, e->as.ternary.else_e, result, e->line, e->col);
                t = result;
            }
            break;
        }
        case WE_MEMBER:
            t = w_analyze_member(s, e);
            break;
        case WE_CALL:
            t = w_analyze_call(s, e);
            break;
        default:
            break;
    }
    return w_finish_expr(s, e, t);
}

static WType w_analyze_lvalue(WSema *s, WExpr *e) {
    if (e->kind == WE_VAR) {
        WLocal *l = w_scope_find(s, e->as.name);
        if (!l) {
            if (w_find_class(s->program, e->as.name))
                w_error(e->line, e->col, "cannot assign to class '%s'", e->as.name);
            w_error(e->line, e->col, "unknown variable '%s'", e->as.name);
        }
        e->local = l;
        e->type = l->type;
        return l->type;
    }
    if (e->kind == WE_FIELD) {
        WType ft = w_analyze_field(s, e);
        e->type = ft;
        return ft;
    }
    if (e->kind == WE_MEMBER)
        w_error(e->line, e->col,
                "assignment to properties is outside MicroWren v1; assign through a method");
    w_error(e->line, e->col, "left side of assignment is not assignable");
}

static void w_analyze_stmt(WSema *s, WStmt *st) {
    if (!st) return;
    switch (st->kind) {
        case WS_CLASS:
            /* Classes were collected before analysis. */
            return;
        case WS_IMPORT:
            w_error(st->line, st->col,
                    "modules and import are outside the supported Wren subset");
        case WS_BLOCK:
            w_scope_push(s);
            for (int i = 0; i < st->as.block.n; i++)
                w_analyze_stmt(s, st->as.block.items[i]);
            w_scope_pop(s);
            return;
        case WS_VAR: {
            WLocal *l = st->as.var.local;
            WType it = w_analyze_expr(s, st->as.var.init);
            w_scope_declare(s, l);
            w_join_type(s, &l->type, it, st->line, st->col, "variable initializer");
            if (l->type.kind != WT_UNKNOWN) {
                w_constrain_expr(s, st->as.var.init, l->type, st->line, st->col);
                if (it.kind == WT_UNKNOWN) {
                    it = w_analyze_expr(s, st->as.var.init);
                    w_join_type(s, &l->type, it, st->line, st->col, "variable initializer");
                }
            }
            return;
        }
        case WS_EXPR:
            (void)w_analyze_expr(s, st->as.expr.expr);
            return;
        case WS_IF: {
            WType ct = w_analyze_expr(s, st->as.ifs.cond);
            if (ct.kind != WT_UNKNOWN && ct.kind != WT_BOOL)
                w_error(st->line, st->col, "if condition must be Bool, got %s",
                        w_type_name(ct));
            w_constrain_expr(s, st->as.ifs.cond, w_type_basic(WT_BOOL), st->line, st->col);
            w_analyze_stmt(s, st->as.ifs.then_s);
            w_analyze_stmt(s, st->as.ifs.else_s);
            return;
        }
        case WS_WHILE: {
            WType ct = w_analyze_expr(s, st->as.whiles.cond);
            if (ct.kind != WT_UNKNOWN && ct.kind != WT_BOOL)
                w_error(st->line, st->col, "while condition must be Bool, got %s",
                        w_type_name(ct));
            w_constrain_expr(s, st->as.whiles.cond, w_type_basic(WT_BOOL), st->line, st->col);
            s->loop_depth++;
            w_analyze_stmt(s, st->as.whiles.body);
            s->loop_depth--;
            return;
        }
        case WS_FOR: {
            WType a = w_analyze_expr(s, st->as.fors.start);
            WType b = w_analyze_expr(s, st->as.fors.end);
            if (a.kind != WT_UNKNOWN && a.kind != WT_INT)
                w_error(st->line, st->col, "for range start must be an integer");
            if (b.kind != WT_UNKNOWN && b.kind != WT_INT)
                w_error(st->line, st->col, "for range end must be an integer");
            w_constrain_expr(s, st->as.fors.start, w_type_basic(WT_INT), st->line, st->col);
            w_constrain_expr(s, st->as.fors.end, w_type_basic(WT_INT), st->line, st->col);
            w_scope_push(s);
            WLocal *l = st->as.fors.local;
            w_join_type(s, &l->type, w_type_basic(WT_INT), st->line, st->col, "loop variable");
            w_scope_declare(s, l);
            s->loop_depth++;
            w_analyze_stmt(s, st->as.fors.body);
            s->loop_depth--;
            w_scope_pop(s);
            return;
        }
        case WS_BREAK:
        case WS_CONTINUE:
            if (s->loop_depth == 0)
                w_error(st->line, st->col, "'%s' outside a loop",
                        st->kind == WS_BREAK ? "break" : "continue");
            return;
        case WS_RETURN: {
            WMethod *m = s->current_method;
            if (!m) w_error(st->line, st->col, "'return' outside a method");
            m->saw_any_return = true;
            if (st->as.ret) {
                if (m->kind == WM_CTOR)
                    w_error(st->line, st->col, "constructors cannot return a value");
                m->saw_value_return = true;
                if (m->ret.kind != WT_UNKNOWN && m->ret.kind != WT_VOID)
                    w_constrain_expr(s, st->as.ret, m->ret, st->line, st->col);
                WType rt = w_analyze_expr(s, st->as.ret);
                if (rt.kind == WT_UNKNOWN && m->ret.kind != WT_UNKNOWN) {
                    w_constrain_expr(s, st->as.ret, m->ret, st->line, st->col);
                    rt = w_analyze_expr(s, st->as.ret);
                }
                if (rt.kind != WT_UNKNOWN) {
                    if (rt.kind == WT_VOID)
                        w_error(st->line, st->col, "cannot return a void value");
                    w_join_type(s, &m->ret, rt, st->line, st->col, "method return value");
                }
            } else if (s->strict && m->kind != WM_CTOR &&
                       m->ret.kind != WT_VOID && m->ret.kind != WT_UNKNOWN) {
                w_error(st->line, st->col,
                        "method '%s' must return a %s value", m->name, w_type_name(m->ret));
            }
            return;
        }
    }
}

static void w_analyze_method(WSema *s, WMethod *m) {
    s->current_class = m->owner;
    s->current_method = m;
    s->loop_depth = 0;
    w_scope_push(s);
    if (m->kind == WM_GETTER) {
        m->saw_value_return = true;
        if (m->ret.kind != WT_UNKNOWN)
            w_constrain_expr(s, m->getter_expr, m->ret, m->line, m->col);
        WType t = w_analyze_expr(s, m->getter_expr);
        if (t.kind == WT_UNKNOWN && m->ret.kind != WT_UNKNOWN) {
            w_constrain_expr(s, m->getter_expr, m->ret, m->line, m->col);
            t = w_analyze_expr(s, m->getter_expr);
        }
        if (t.kind != WT_UNKNOWN) {
            if (t.kind == WT_VOID)
                w_error(m->line, m->col, "getter cannot return a void value");
            w_join_type(s, &m->ret, t, m->line, m->col, "getter result");
        }
    } else {
        for (int i = 0; i < m->nparams; i++)
            w_scope_declare(s, m->params[i].local);
        w_analyze_stmt(s, m->body);
    }
    w_scope_pop(s);
    s->current_method = NULL;
    s->current_class = NULL;
}

static bool w_stmt_always_returns(WStmt *st) {
    if (!st) return false;
    switch (st->kind) {
        case WS_RETURN:
            return true;
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                if (w_stmt_always_returns(st->as.block.items[i])) return true;
            return false;
        case WS_IF:
            return st->as.ifs.else_s &&
                   w_stmt_always_returns(st->as.ifs.then_s) &&
                   w_stmt_always_returns(st->as.ifs.else_s);
        default:
            return false;
    }
}

static void w_check_program_types(WSema *s) {
    WProgram *p = s->program;
    for (int i = 0; i < p->nclasses; i++) {
        WClass *c = p->classes[i];
        for (int j = 0; j < c->nfields; j++) {
            WField *f = &c->fields[j];
            if (f->type.kind == WT_UNKNOWN)
                w_error(f->line, f->col,
                        "cannot infer the type of field '%s' in class '%s'",
                        f->name, c->name);
            if (f->type.kind == WT_CLASS)
                w_error(f->line, f->col,
                        "class-valued field '%s' is outside MicroWren v1; objects have value semantics and must be passed explicitly",
                        f->name);
        }
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            for (int k = 0; k < m->nparams; k++) {
                WLocal *pl = m->params[k].local;
                if (pl->type.kind == WT_UNKNOWN)
                    w_error(m->params[k].line, m->params[k].col,
                            "cannot infer the type of parameter '%s' of '%s.%s'; call the method or use it in a typed operation",
                            pl->name, c->name, m->name);
            }
            if (m->kind == WM_METHOD && m->ret.kind != WT_VOID &&
                m->ret.kind != WT_UNKNOWN && !w_stmt_always_returns(m->body)) {
                w_error(m->line, m->col,
                        "method '%s' must return %s on every path (MicroWren has no null fallback)",
                        m->name, w_type_name(m->ret));
            }
        }
    }
}

static void w_analyze_pass(WSema *s, bool strict) {
    s->strict = strict;
    s->changed = false;
    s->current_class = NULL;
    s->current_method = NULL;
    s->scope = NULL;
    s->loop_depth = 0;

    WProgram *p = s->program;
    for (int i = 0; i < p->nclasses; i++) {
        for (int j = 0; j < p->classes[i]->nmethods; j++) {
            WMethod *m = &p->classes[i]->methods[j];
            m->saw_value_return = false;
            m->saw_any_return = false;
        }
    }

    w_scope_push(s);
    for (int i = 0; i < p->ntop; i++) {
        WStmt *st = p->top[i];
        if (st->kind != WS_CLASS) w_analyze_stmt(s, st);
    }
    w_scope_pop(s);

    for (int i = 0; i < p->nclasses; i++) {
        for (int j = 0; j < p->classes[i]->nmethods; j++) {
            WMethod *m = &p->classes[i]->methods[j];
            w_analyze_method(s, m);
        }
    }
    /* A method with no value-returning return statement has type void. */
    for (int i = 0; i < p->nclasses; i++) {
        for (int j = 0; j < p->classes[i]->nmethods; j++) {
            WMethod *m = &p->classes[i]->methods[j];
            if (m->kind != WM_GETTER && m->kind != WM_CTOR && !m->saw_value_return)
                w_join_type(s, &m->ret, w_type_basic(WT_VOID), m->line, m->col,
                            "method result");
        }
    }
    s->scope = NULL;
}

static void w_analyze(WProgram *program, WArena *arena) {
    WSema s;
    memset(&s, 0, sizeof(s));
    s.arena = arena;
    s.program = program;
    w_validate_program(&s);

    for (int iter = 0; iter < 64; iter++) {
        s.pass = iter;
        w_analyze_pass(&s, false);
        if (!s.changed) break;
        if (iter == 63)
            w_error(0, 0, "type inference did not converge after 64 passes");
    }
    for (int iter = 0; iter < 8; iter++) {
        w_analyze_pass(&s, true);
        if (!s.changed) break;
    }
    w_check_program_types(&s);
}
