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
