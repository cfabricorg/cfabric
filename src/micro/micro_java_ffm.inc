/* A statically resolvable subset of java.lang.foreign. Keep each descriptor
 * next to its C symbol. Only pass Arena strings to read-only C parameters. */
static const struct {
    const char *symbol;
    int result, args[3];
} foreign[] = {
    {"abs", J_INT, {J_INT}}, {"llabs", J_LONG, {J_LONG}},
    {"toupper", J_INT, {J_INT}}, {"tolower", J_INT, {J_INT}},
    {"puts", J_INT, {J_ADDRESS}}, {"strlen", J_LONG, {J_ADDRESS}},
    {"strcmp", J_INT, {J_ADDRESS, J_ADDRESS}},
    {"sqrt", J_DOUBLE, {J_DOUBLE}}, {"sin", J_DOUBLE, {J_DOUBLE}},
    {"cos", J_DOUBLE, {J_DOUBLE}}, {"pow", J_DOUBLE, {J_DOUBLE, J_DOUBLE}}
};

static int layout(void) {
    if (take_name("ValueLayout")) expect('.');
    if (take_name("JAVA_INT")) return J_INT;
    if (take_name("JAVA_LONG")) return J_LONG;
    if (take_name("JAVA_DOUBLE")) return J_DOUBLE;
    if (take_name("ADDRESS")) return J_ADDRESS;
    JERR(j.pos, "unsupported Java foreign layout '%.*s'", NAME(j.pos));
}

static bool bound_type(int type) {
    JVar *v = local(j.pos);
    return v && v->type == type;
}

static void linker(void) {
    if (bound_type(J_LINKER)) { j.pos++; return; }
    expect_name("Linker"); expect('.'); expect_name("nativeLinker"); expect('('); expect(')');
}

static void default_lookup(void) {
    linker(); expect('.'); expect_name("defaultLookup"); expect('('); expect(')');
}

static int downcall(void) {
    linker(); expect('.'); expect_name("downcallHandle"); expect('(');
    if (bound_type(J_LOOKUP)) j.pos++;
    else default_lookup();
    expect('.');
    bool optional = take_name("find");
    if (!optional) expect_name("findOrThrow");
    expect('(');
    int sym = j.pos;
    CfStr s = tokens[sym].text;
    if (!at(sym, J_STRING)) JERR(sym, "Java foreign lookup needs a literal C symbol");
    int id = -1;
    for (size_t i = 0; i < sizeof(foreign) / sizeof(*foreign); i++)
        if (cf_str_eq(cf_str(s.ptr + 1, s.len - 2), cf_str_cstr(foreign[i].symbol))) id = (int)i;
    if (id < 0) JERR(sym, "unsupported Java foreign symbol %.*s", NAME(sym));
    j.pos++;
    expect(')');
    if (optional) { expect('.'); expect_name("orElseThrow"); expect('('); expect(')'); }
    expect(','); expect_name("FunctionDescriptor"); expect('.'); expect_name("of"); expect('(');
    bool valid = layout() == foreign[id].result;
    int n = 0;
    while (take(',')) {
        int type = layout();
        if (n >= 2 || type != foreign[id].args[n]) valid = false;
        n++;
    }
    if (!valid || foreign[id].args[n]) JERR(sym, "wrong FunctionDescriptor for %s", foreign[id].symbol);
    expect(')'); expect(')');
    return id;
}

static JValue invoke(int id) {
    expect('.'); expect_name("invokeExact"); expect('(');
    const char *args = "";
    int n = 0;
    if (!at(j.pos, ')')) {
        do {
            JValue arg = expression(1);
            if (n >= 2 || !foreign[id].args[n] || arg.type != foreign[id].args[n])
                JERR(j.pos, "wrong invokeExact argument for %s", foreign[id].symbol);
            args = format("%s%s%s", args, n ? ", " : "", arg.code);
            n++;
        } while (take(','));
    }
    if (foreign[id].args[n]) JERR(j.pos, "missing invokeExact argument for %s", foreign[id].symbol);
    expect(')');
    JValue result = value(foreign[id].result, format("%s(%s)", foreign[id].symbol, args));
    result.exact = result.statement_expr = true;
    return result;
}

static JValue arena_string(void) {
    expect('.'); expect_name("allocateFrom"); expect('(');
    JValue text = expression(1);
    if (text.type != J_STRING) JERR(j.pos, "allocateFrom requires a String");
    expect(')');
    /* Strings are already NUL-terminated and live to the end of the run. */
    return value(J_ADDRESS, text.code);
}

static bool foreign_declaration(void) {
    JVar v = {.fixed = true};
    if (take_name("Linker")) v.type = J_LINKER;
    else if (take_name("SymbolLookup")) v.type = J_LOOKUP;
    else if (take_name("MethodHandle")) v.type = J_HANDLE;
    else if (take_name("MemorySegment")) v.type = J_ADDRESS;
    else return false;
    v.name = name();
    expect('=');
    if (v.type == J_LINKER) linker();
    else if (v.type == J_LOOKUP) default_lookup();
    else if (v.type == J_HANDLE) v.extra = downcall();
    else {
        if (!bound_type(J_ARENA)) JERR(j.pos, "expected a confined Java Arena");
        j.pos++;
        JValue address = arena_string();
        OUT("const char *v%d = %s;\n", v.name, address.code);
    }
    bind(v);
    return true;
}

static void arena_block(void) {
    int saved = j.nlocal;
    expect('('); expect_name("Arena");
    int var = name();
    expect('='); expect_name("Arena"); expect('.'); expect_name("ofConfined"); expect('('); expect(')'); expect(')');
    bind((JVar){.name = var, .type = J_ARENA, .fixed = true});
    block();
    j.nlocal = saved;
}
