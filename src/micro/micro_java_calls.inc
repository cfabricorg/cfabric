/* Invocation conversion allows widening, never assignment-style narrowing. */
static bool convertible(int from, int to) {
    if (from == to || derives(from, to)) return true;
    if (from == J_NULLREF) return reference_type(to);
    if (j.object && to == j.object) return reference_type(from);
    switch (from) {
    case J_BYTE: return to == J_SHORT || convertible(J_SHORT, to);
    case J_SHORT: case J_CHAR: return to == J_INT || convertible(J_INT, to);
    case J_INT: return to == J_LONG || convertible(J_LONG, to);
    case J_LONG: return to == J_FLOAT || to == J_DOUBLE;
    case J_FLOAT: return to == J_DOUBLE;
    default: return false;
    }
}

static bool accepts(int type, JValue arg) {
    if (arg.type != J_UNKNOWN) return convertible(arg.type, type);
    int sam = functional_method(type);
    if (!sam) return false;
    int pos = arg.binding, n = 1;
    if (at(pos, '(')) {
        n = !at(pos + 1, ')');
        for (int i = pos + 1; i < tokens[pos].match; i++) n += at(i, ',');
    }
    return n == members[sam].count;
}

static bool more_specific(JMember *a, JMember *b) {
    for (int k = 0; k < a->count; k++)
        if (!convertible(a->params[k].type, b->params[k].type)) return false;
    return true;
}

static int resolve(int c, int token, JValue *args, int n) {
    int ids[J_MEMBERS], count = 0, best = 0;
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (!m->method || m->count != n) continue;
        if (!token) {
            if (!m->ctor || m->owner != c) continue;
        } else if (m->ctor || !same(token, m->name) || !derives(c, m->owner) ||
                   lookup(c, token, i, false) != i) continue;
        int k = 0;
        while (k < n && accepts(m->params[k].type, args[k])) k++;
        if (k != n) continue;
        ids[count++] = i;
        if (!best || more_specific(m, &members[best])) best = i;
    }
    int pos = token ? token : classes[c].name;
    if (!best) JERR(pos, "no matching Java overload for '%.*s'", NAME(pos));
    for (int i = 0; i < count; i++)
        if (!more_specific(&members[best], &members[ids[i]]))
            JERR(pos, "ambiguous Java overload for '%.*s'", NAME(pos));
    return best;
}

static const char *require_receiver(int c, int token, const char *receiver) {
    if (!receiver) JERR(token, "instance member '%.*s' requires an object", NAME(token));
    if (!j.exceptions || !strcmp(receiver, "self")) return receiver;
    return checked(c, format("jnonnull(%s)", receiver)).code;
}

/* Parse arguments once. Delay target-typed lambdas until overload resolution
 * has identified their functional interface. */
static JValue call(int c, int token, const char *receiver, bool direct) {
    JValue args[J_PARAMS];
    int n = 0;
    expect('(');
    if (!at(j.pos, ')')) {
        do {
            if (n == J_PARAMS) JERR(j.pos, "too many Java arguments");
            if (lambda_start()) {
                args[n++] = (JValue){.type = J_UNKNOWN, .binding = j.pos};
                skip_expression();
            } else args[n++] = expression(1);
        } while (take(','));
    }
    expect(')');
    int id = resolve(c, token, args, n);
    JMember *m = &members[id];
    bool construct = !token && !receiver;
    if (!token && receiver && c == j.owner) {
        members[j.method].delegates = id;
        for (int p = id; p; p = members[p].delegates)
            if (p == j.method) JERR(m->name, "recursive Java constructor invocation");
    }
    if (token && !m->shared) {
        receiver = require_receiver(c, token, receiver);
        if (direct && !m->body) JERR(token, "cannot call abstract Java method via super");
    }
    const char *list = receiver && !m->shared ? receiver : "";
    for (int k = 0; k < n; k++) {
        int type = m->params[k].type;
        JValue v = args[k];
        if (v.type == J_UNKNOWN) {
            int end = j.pos;
            j.pos = v.binding;
            v = target_expression(type);
            j.pos = end;
        } else v = as_target(type, v);
        list = format("%s%s%s", list, *list ? ", " : "", v.code);
    }
    int type = construct ? c : m->type;
    const char *code;
    if (construct) code = format("jn%d(%s)", id, list);
    else if (!token) code = format("jc%d(%s)", id, list);
    else code = format("j%c%d(%s)", direct || m->shared ? 'm' : 'v', id, list);
    if (j.exceptions) {
        if (type != J_VOID) code = checked(type, code).code;
        else code = format("({ %s; if (je) %s (void)0; })", code, propagate());
    }
    return (JValue){.type = type, .code = code, .statement_expr = true};
}
