/* Each constant is a static final singleton. Set its identity before the
 * user constructor so name() and ordinal() also work during initialization. */
static bool constant_id(int c, int id) {
    int index = id - classes[c].first_constant;
    return is_enum(c) && index >= 0 && index < classes[c].constants;
}

static void initialize_constant(int id) {
    JMember *m = &members[id];
    int c = m->owner;
    /* A static initializer in an earlier class can refer to a later constant. */
    if (id > classes[c].first_constant && !members[id - 1].initialized)
        for (int i = classes[c].first_constant; i < id; i++) initialize_field(i);
    const char *obj = format("jf%d", id);
    JValue init = at(j.pos, '(') ? call(c, 0, obj, true) : invoke_java(c, 0, obj, true, NULL, 0);
    mb_printf(j.preamble, "%s = jalloc(sizeof(JObject)); %s->tag = %d; %s->ename = \"%.*s\"; "
              "%s->ordinal = %d; %s;\n", obj, obj, c, obj, NAME(m->name), obj,
              id - classes[c].first_constant, init.code);
}

static bool enum_builtin(int token) {
    return named(token, "values") || named(token, "valueOf") || named(token, "name") ||
           named(token, "ordinal") || named(token, "toString");
}

static JValue enum_method(int c, int token, const char *receiver) {
    expect('(');
    JValue v;
    if (j.static_init && classes[c].constants && (named(token, "values") || named(token, "valueOf")))
        initialize_field(classes[c].first_constant + classes[c].constants - 1);
    if (named(token, "values")) v = value(array_type(c), format("jvalues%d()", c));
    else if (named(token, "valueOf")) {
        JValue s = expression(1);
        check_type(J_STRING, s.type, token);
        v = checked(c, format("jvalue%d(%s)", c, s.code));
    } else {
        receiver = require_receiver(c, token, receiver);
        bool ord = named(token, "ordinal");
        v = value(ord ? J_INT : J_STRING, format("(%s)->%s", receiver, ord ? "ordinal" : "ename"));
    }
    expect(')');
    v.statement_expr = true;
    return v;
}

static void enum_runtime(void) {
    OUT("static const char *jenumtext(JObject *o) { return o ? o->ename : \"null\"; }\n");
    for (int c = 1; c <= j.nclass; c++) {
        JClass *cl = &classes[c];
        if (!cl->enumeration) continue;
        OUT("static JArray *jvalues%d(void) { JArray *a = jarray(%d, sizeof(JObject *));\n", c, cl->constants);
        for (int i = 0; i < cl->constants; i++)
            OUT("((JObject **)a->data)[%d] = jf%d;\n", i, cl->first_constant + i);
        OUT("return a; }\nstatic JObject *jvalue%d(const char *s) {\n", c);
        OUT("if (!s) { jfail(%d, \"null enum name\"); return 0; }\n", exception_tag(EX_NullPointerException));
        for (int i = 0; i < cl->constants; i++) {
            int id = cl->first_constant + i;
            OUT("if (!strcmp(s, \"%.*s\")) return jf%d;\n", NAME(members[id].name), id);
        }
        OUT("jfail(%d, \"unknown enum constant\"); return 0; }\n", exception_tag(EX_IllegalArgumentException));
    }
}
