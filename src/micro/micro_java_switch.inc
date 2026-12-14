/* Keep the tests separate from the bodies. A jump to the matching label
 * preserves colon fall-through even when default appears in the middle. */
typedef struct { int arm; const char *test; int type; } JCase;
static JCase cases[J_TOKENS / 2];

static bool switch_integer(int type) {
    return type == J_BYTE || type == J_SHORT || type == J_CHAR || type == J_INT;
}

static int switch_type(int a, int b, int pos) {
    if (b == J_VOID) JERR(pos, "expected a Java switch value");
    if (a == J_UNKNOWN || derives(a, b) || (a == J_NULLREF && reference_type(b))) return b;
    if (b == J_NULLREF && reference_type(a)) return a;
    check_type(a, b, pos);
    if (a == b || a > 0) return a;
    if (a == J_DOUBLE || b == J_DOUBLE) return J_DOUBLE;
    if (a == J_FLOAT || b == J_FLOAT) return J_FLOAT;
    return a == J_LONG || b == J_LONG ? J_LONG : J_INT;
}

static bool covers(int type, int other) {
    return type == other || type == j.object || derives(other, type);
}

static JValue parse_switch(bool as_value) {
    bool total = false, patterned = false;
    int null_arm = 0, constants = 0;
    int result = J_UNKNOWN;
    int id = j.pos, saved = j.nlocal, first = j.ncase, fallback = 0, style = 0;
    expect(K_SWITCH); expect('(');
    JValue key = expression(1);
    if (!switch_integer(key.type) && !reference_type(key.type)) JERR(id, "invalid Java switch type");
    expect(')'); expect('{');
    size_t mark = j.out->len;
    OUT("%s js%d = %s;\n", ctype(key.type), id, key.code);
    key.code = format("js%d", id);
    OUT("goto jtest%d;\n", id);
    while (!take('}')) {
        int arm = j.pos, scope = j.nlocal;
        bool pattern = false;
        if (take(K_DEFAULT)) {
            if (fallback) JERR(arm, "duplicate Java default");
            fallback = arm;
        } else {
            expect(K_CASE);
            if (take(K_NULL)) {
                if (!reference_type(key.type) || null_arm) JERR(arm, "invalid or duplicate null case");
                null_arm = arm;
                if (take(',')) {
                    expect(K_DEFAULT);
                    if (fallback) JERR(arm, "duplicate Java default");
                    fallback = arm;
                }
            } else if (at(j.pos, K_FINAL) || (type_at(j.pos) != J_UNKNOWN && !at(j.pos + 1, '.'))) {
                pattern = patterned = true;
                JValue test = type_pattern(key, arm, true);
                int type = patterns[test.pattern].type;
                for (int i = first; i < j.ncase; i++)
                    if (cases[i].type && covers(cases[i].type, type)) JERR(arm, "dominated Java pattern");
                bind_patterns(test.pattern);
                bool guarded = take_name("when");
                if (guarded) {
                    JValue guard = condition();
                    test.code = format("(%s && %s)", test.code, guard.code);
                    bind_patterns(guard.pattern);
                } else total |= covers(type, key.type);
                cases[j.ncase++] = (JCase){arm, test.code, guarded ? 0 : type};
            } else do {
                const char *test;
                if (is_enum(key.type)) {
                    if (type_at(j.pos) == key.type && at(j.pos + 1, '.')) j.pos += 2;
                    int field = lookup(key.type, name(), 0, false);
                    if (!constant_id(key.type, field)) JERR(arm, "expected enum constant");
                    test = format("js%d == jf%d", id, field);
                    constants++;
                } else {
                    j.case_label = true;
                    JValue v = expression(1);
                    j.case_label = false;
                    if (key.type == J_STRING ? v.type != J_STRING : !switch_integer(key.type) || !switch_integer(v.type))
                        JERR(arm, "incompatible Java case label");
                    test = key.type == J_STRING ? format("!strcmp(js%d, %s)", id, v.code)
                                                : format("js%d == (%s)", id, v.code);
                }
                for (int i = first; i < j.ncase; i++)
                    if (!strcmp(test, cases[i].test)) JERR(arm, "duplicate Java case");
                cases[j.ncase++] = (JCase){arm, test, 0};
            } while (take(','));
        }
        if (as_value && !at(j.pos, ARROW)) JERR(arm, "switch expression requires arrow rules");
        if (!style) style = at(j.pos, ARROW) ? ARROW : ':';
        expect(style);
        OUT("jcase%d: ;\n", arm);
        if (style == ARROW) {
            if (as_value && !at(j.pos, K_THROW)) {
                if (at(j.pos, '{')) JERR(j.pos, "switch expression requires a value or throw");
                JValue v = expression(1);
                result = switch_type(result, v.type, arm);
                OUT("jr%d = %s;\n", id, v.code);
                expect(';');
            } else if (at(j.pos, '{') || at(j.pos, K_THROW) || named(j.pos, "System")) statement();
            else {
                expression_list(false);
                OUT(";\n");
                expect(';');
            }
            OUT("goto jbreak%d;\n", id);
            j.nlocal = scope;
        } else {
            while (!at(j.pos, K_CASE) && !at(j.pos, K_DEFAULT) && !at(j.pos, '}')) statement();
            if (pattern) j.nlocal = scope;
        }
    }
    OUT("goto jbreak%d; jtest%d: ;\n", id, id);
    if (null_arm) OUT("if (!js%d) goto jcase%d;\n", id, null_arm);
    else if (reference_type(key.type))
        OUT("if (!js%d) { jfail(%d, \"null switch selector\"); %s }\n", id, exception_tag(EX_NullPointerException), propagate());
    if (total && fallback) JERR(id, "unconditional Java pattern conflicts with default");
    if (is_enum(key.type) && constants == classes[key.type].constants) total = true;
    if (patterned && !total && !fallback) JERR(id, "non-exhaustive Java pattern switch");
    for (int i = first; i < j.ncase; i++) OUT("if (%s) goto jcase%d;\n", cases[i].test, cases[i].arm);
    if (fallback) OUT("goto jcase%d;\n", fallback);
    j.ncase = first;
    j.nlocal = saved;
    if (!as_value) return value(J_VOID, NULL);
    if ((!fallback && !total) || result == J_UNKNOWN) JERR(id, "switch expression needs a default and a value");
    /* Keep evaluation inside the enclosing expression (including short-circuit
     * operands). The result type becomes known only after the last rule. */
    const char *code = format("({ %s jr%d; %s jbreak%d: ; jr%d; })",
                              ctype(result), id, j.out->data + mark, id, id);
    j.out->len = mark;
    j.out->data[mark] = 0;
    return value(result, code);
}
