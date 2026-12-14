/* A class tag also identifies its inherited interfaces. Emit tests once all
 * lambda implementations (which have their own tags) have been discovered. */
static void emit_type_tests(void) {
    for (int type = 1; type <= j.nclass; type++) {
        if (!classes[type].matched) continue;
        OUT("static bool jis%d(JObject *o) { return o && (0", type);
        for (int c = 1; c <= j.nclass + j.nlambda; c++) {
            int base = c <= j.nclass ? c : lambdas[c - j.nclass - 1].iface;
            if (derives(base, type)) OUT(" || o->tag == %d", c);
        }
        OUT("); }\n");
    }
}

static JValue instance_test(JValue v, int type, int pos) {
    if ((v.type != J_NULLREF && !reference_type(v.type)) || !reference_type(type))
        JERR(pos, "Java type test requires reference types");
    if (v.type == J_NULLREF || type == v.type || type == j.object)
        return value(J_BOOL, format("((%s) != 0)", v.code));
    if (v.type == j.object && type < 0) {
        int n = ++j.temp;
        return value(J_BOOL, format("({ JObject *jo%d = %s; jo%d && jo%d->tag == %d; })",
                                    n, v.code, n, n, type));
    }
    if (type <= 0 || v.type <= 0 || (!derives(type, v.type) && !derives(v.type, type) &&
        !classes[type].iface && !classes[v.type].iface)) JERR(pos, "incompatible Java type test");
    classes[type].matched = true;
    return value(J_BOOL, format("jis%d(%s)", type, v.code));
}

/* A positive list is in scope on true, a negative one on false. The C
 * storage is local to the function, independent of the Java name scope. */
static JVar patterns[MAX_LOCALS + 1];

static void bind_patterns(int list) {
    for (int p = list; p > 0; p = patterns[p].extra) bind(patterns[p]);
}

static int join_patterns(int a, int b) {
    if (b <= 0) return a > 0 ? a : 0;
    if (a > 0) {
        int p = b;
        while (patterns[p].extra) p = patterns[p].extra;
        patterns[p].extra = a;
    }
    return b;
}

static JValue type_pattern(JValue v, int pos, bool required) {
    bool fixed = take(K_FINAL);
    int type = read_type();
    if (!required && !fixed && !at(j.pos, ID)) return instance_test(v, type, pos);
    int var = name();
    if (local(var)) JERR(var, "duplicate Java pattern variable");
    const char *tmp = format("jp%d", var);
    JValue test = instance_test(value(v.type, tmp), type, pos);
    const char *get = v.type == j.object && type < 0 ? format("(%s)%s->payload", ctype(type), tmp) : tmp;
    if (j.npattern == MAX_LOCALS) JERR(pos, "too many Java patterns");
    patterns[++j.npattern] = (JVar){.name = var, .type = type, .fixed = fixed};
    test.pattern = j.npattern;
    test.code = format("({ %s %s = %s; (%s) && ((v%d = %s) != 0); })",
                       ctype(v.type), tmp, v.code, test.code, var, get);
    return test;
}

static void declare_patterns(size_t start) {
    if (!j.npattern) return;
    MicroBuf decl;
    mb_init(&decl);
    for (int i = 1; i <= j.npattern; i++)
        mb_printf(&decl, "%s v%d;\n", ctype(patterns[i].type), patterns[i].name);
    size_t len = j.out->len - start;
    mb_putn(j.out, decl.data, decl.len);
    char *body = j.out->data + start;
    memmove(body + decl.len, body, len);
    memcpy(body, decl.data, decl.len);
    mb_free(&decl);
    j.npattern = 0;
}
