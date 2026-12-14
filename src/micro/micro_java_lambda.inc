/* Each lambda is an object implementing a single abstract method. Its body
 * is emitted after ordinary methods so creation never splices a function
 * definition into an expression. Captures live alongside the object. */
typedef struct {
    int iface, sam, method, end, first, count;
} JLambda;
static JLambda lambdas[J_MEMBERS];
static JVar captures[J_TOKENS];

static JValue as_target(int type, JValue v) {
    if (j.object && type == j.object && (v.type == J_STRING || is_array(v.type)))
        return value(type, format("jbox((void *)(%s), %d)", v.code, v.type));
    return v;
}

static bool lambda_start(void) {
    int end = at(j.pos, '(') ? tokens[j.pos].match : j.pos;
    return at(end + 1, ARROW) && (end != j.pos || at(end, ID));
}

static JValue target_expression(int type) {
    if (!lambda_start()) return as_target(type, expression(1));
    int sam = functional_method(type);
    if (!sam) JERR(j.pos, "lambda requires a functional Java interface");
    if (j.nmember + j.nlambda >= J_MEMBERS) JERR(j.pos, "too many Java lambdas");
    int id = j.nlambda++;
    JLambda *l = &lambdas[id];
    *l = (JLambda){.iface = type, .sam = sam, .method = J_MEMBERS - id, .first = j.ncapture};
    JMember *m = &members[l->method], *sig = &members[sam];
    *m = (JMember){.type = sig->type, .owner = j.owner, .shared = members[j.method].shared};
    bool parens = take('('), inferred = parens && named(j.pos, "var") && at(j.pos + 1, ID);
    if (!parens || !at(j.pos, ')')) {
        do {
            if (m->count >= sig->count) JERR(j.pos, "too many Java lambda parameters");
            JVar *v = &m->params[m->count];
            v->type = sig->params[m->count++].type;
            if (inferred) expect_name("var");
            else if (parens && type_at(j.pos) != J_UNKNOWN && !at(j.pos + 1, ',') && !at(j.pos + 1, ')')) {
                if (read_type() != v->type) JERR(j.pos, "wrong Java lambda parameter type");
            }
            v->name = name();
            if (local(v->name)) JERR(v->name, "Java lambda parameter shadows a local");
        } while (parens && take(','));
    }
    if (parens) expect(')');
    if (m->count != sig->count) JERR(j.pos, "wrong number of Java lambda parameters");
    expect(ARROW);
    m->body = j.pos;
    if (at(j.pos, '{')) j.pos = tokens[j.pos].match + 1;
    else skip_expression();
    l->end = j.pos;
    const char *save = "";
    for (int p = m->body; p < l->end; p++) {
        if (!at(p, ID) || at(p - 1, '.')) continue;
        JVar *v = local(p);
        if (!v) continue;
        bool seen = false;
        for (int k = l->first; k < j.ncapture; k++) if (captures[k].name == v->name) seen = true;
        if (seen) continue;
        if (v->written) JERR(p, "captured Java local must be effectively final");
        if (v->type <= J_EXCEPTION && !is_array(v->type)) JERR(p, "unsupported Java lambda capture");
        if (j.ncapture == J_TOKENS) JERR(p, "too many Java lambda captures");
        v->fixed = true;
        captures[j.ncapture++] = *v;
        save = format("%s *(%s *)((long long *)(jl%d + 1) + %d) = v%d;",
                      save, ctype(v->type), id, l->count++, v->name);
    }
    return value(type, format("({ JObject *jl%d = jalloc(sizeof(JObject) + %d * sizeof(long long)); "
                              "jl%d->tag = %d; jl%d->outer = %s; %s jl%d; })",
                              id, l->count, id, j.nclass + id + 1, id, m->shared ? "0" : "self", save, id));
}

static void begin_method(int c, int id);
static void print_statement(void);

static void emit_lambda(int id) {
    JLambda *l = &lambdas[id];
    JMember *m = &members[l->method];
    begin_method(m->owner, l->method);
    OUT("static %s jlambda%d(JObject *closure", ctype(m->type), id);
    for (int k = 0; k < m->count; k++) OUT(", %s v%d", ctype(m->params[k].type), m->params[k].name);
    OUT(") {\n");
    if (!m->shared) OUT("JObject *self = closure->outer;\n");
    for (int k = 0; k < l->count; k++) {
        JVar v = captures[l->first + k];
        bind(v);
        OUT("%s v%d = *(%s *)((long long *)(closure + 1) + %d);\n",
            ctype(v.type), v.name, ctype(v.type), k);
    }
    j.pos = m->body;
    begin_body();
    if (at(j.pos, '{')) block();
    else if (m->type == J_VOID && named(j.pos, "System")) print_statement();
    else {
        JValue result = target_expression(m->type);
        if (m->type != J_VOID) check_type(m->type, result.type, m->body);
        OUT("%s%s;\n", m->type == J_VOID ? "" : "return ", result.code);
    }
    end_body();
    if (j.pos != l->end) JERR(j.pos, "invalid Java lambda body");
    OUT("}\n");
}
