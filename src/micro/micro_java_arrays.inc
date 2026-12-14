/* Each dimension has its own length and storage. Accesses yield an lvalue,
 * evaluating the array and index once even for a compound assignment. */
static JValue checked(int type, const char *code) {
    int t = ++j.temp;
    return value(type, format("({ %s jt%d = %s; if (je) %s jt%d; })",
                               ctype(type), t, code, propagate(), t));
}

static void index_type(int type) {
    if (type != J_INT && type != J_BYTE && type != J_SHORT && type != J_CHAR)
        JERR(j.pos, "Java array index or size must be an integer");
}

static JValue subscript(JValue a, JValue index) {
    index_type(index.type);
    int t = ++j.temp, elem = a.type + J_DIM;
    const char *ty = ctype(elem);
    const char *ptr = format("({ void *jp%d = jat(%s, %s, sizeof(%s)); if (je) %s jp%d; })",
                             t, a.code, index.code, ty, propagate(), t);
    JValue v = value(elem, format("(*((%s *)%s))", ty, ptr));
    v.writable = true;
    return v;
}

static JValue array_literal(int type) {
    if (!is_array(type)) JERR(j.pos, "unexpected Java array initializer");
    int elem = type + J_DIM, t = ++j.temp, n = 0;
    const char *body = "";
    expect("{");
    while (!at(j.pos, "}")) {
        JValue v = at(j.pos, "{") ? array_literal(elem) : target_expression(elem);
        check_type(elem, v.type, j.pos);
        body = format("%s ((%s *)ja%d->data)[%d] = %s;", body, ctype(elem), t, n++, v.code);
        if (!take(",")) break;
    }
    expect("}");
    return value(type, format("({ JArray *ja%d = jarray(%d, sizeof(%s)); %s ja%d; })",
                              t, n, ctype(elem), body, t));
}

static JValue new_array(int type) {
    int dims = 0, t = ++j.temp, leaf = type;
    const char *sizes = "";
    while (take("[")) {
        type = array_type(type);
        if (take("]")) {
            leaf = array_type(leaf);
        } else {
            if (is_array(leaf)) JERR(j.pos, "missing outer array size");
            JValue size = expression(1);
            index_type(size.type);
            sizes = format("%s jd%d[%d] = %s;", sizes, t, dims++, size.code);
            expect("]");
        }
    }
    if (!dims) return array_literal(type);
    const char *code = format("({ int jd%d[%d]; %s jmatrix(jd%d, %d, sizeof(%s)); })",
                              t, dims, sizes, t, dims, ctype(leaf));
    return checked(type, code);
}

static bool enhanced_for(void) {
    int start = j.pos;
    bool fixed = take("final");
    if (type_at(j.pos) != J_UNKNOWN && !at(j.pos + 1, ".")) {
        int type = read_type();
        if (identifier(j.pos) && at(j.pos + 1, ":")) {
            int var = name();
            expect(":");
            JValue a = expression(1);
            if (!is_array(a.type)) JERR(var, "enhanced for requires a Java array");
            check_type(type, a.type + J_DIM, var);
            expect(")");
            bind((JVar){.name = var, .type = type, .fixed = fixed});
            OUT("{ JArray *ja%d = %s; int jl%d = jlength(ja%d); if (je) %s\n",
                var, a.code, var, var, propagate());
            OUT("for (int ji%d = 0; ji%d < jl%d; ji%d++) {\n", var, var, var, var);
            OUT("%s v%d = ((%s *)ja%d->data)[ji%d];\n", ctype(type), var,
                ctype(a.type + J_DIM), var, var);
            loop_body();
            OUT("} }\n");
            return true;
        }
    }
    j.pos = start;
    return false;
}

static void array_runtime(void) {
    mb_puts(j.out,
        "typedef struct { int length; void *data; } JArray;\n"
        "static JArray *jarray(int n, size_t width) {\n"
        "    JArray *a = jalloc(sizeof(JArray) + n * width);\n"
        "    a->length = n; a->data = a + 1; return a;\n"
        "}\n"
        "static JArray *jmatrix(int *dims, int count, size_t width) {\n");
    OUT("    for (int i = 0; i < count; i++) if (dims[i] < 0) { je = %d; jmessage = \"negative array size\"; return 0; }\n", J_NEGATIVE_SIZE);
    mb_puts(j.out,
        "    int n = dims[0];\n"
        "    if (count == 1) return jarray(n, width);\n"
        "    JArray *a = jarray(n, sizeof(JArray *));\n"
        "    for (int i = 0; i < n; i++) ((JArray **)a->data)[i] = jmatrix(dims + 1, count - 1, width);\n"
        "    return a;\n"
        "}\n"
        "static int jlength(JArray *a) {\n");
    OUT("    if (!a) { je = %d; jmessage = \"null array\"; return 0; } return a->length; }\n", J_NULL);
    OUT("static void *jat(JArray *a, int i, size_t width) {\n"
        "    int n = jlength(a); if (je) return 0;\n"
        "    if (i < 0 || i >= n) { je = %d; jmessage = \"array index out of bounds\"; return 0; }\n"
        "    return (char *)a->data + i * width; }\n", J_ARRAY_BOUNDS);
}
