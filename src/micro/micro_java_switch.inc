/* Keep the tests separate from the bodies. A jump to the matching label
 * preserves colon fall-through even when default appears in the middle. */
typedef struct { int arm; const char *test; } JCase;
static JCase cases[J_TOKENS / 2];

static bool switch_integer(int type) {
    return type == J_BYTE || type == J_SHORT || type == J_CHAR || type == J_INT;
}

static int switch_type(int a, int b, int pos) {
    if (b == J_VOID) JERR(pos, "expected a Java switch value");
    if (a == J_UNKNOWN || derives(a, b)) return b;
    check_type(a, b, pos);
    if (a == b || a > 0) return a;
    if (a == J_DOUBLE || b == J_DOUBLE) return J_DOUBLE;
    if (a == J_FLOAT || b == J_FLOAT) return J_FLOAT;
    return a == J_LONG || b == J_LONG ? J_LONG : J_INT;
}

static JValue parse_switch(bool as_value) {
    int result = J_UNKNOWN;
    int id = j.pos, saved = j.nlocal, first = j.ncase, fallback = 0, style = 0;
    expect(K_SWITCH); expect('(');
    JValue key = expression(1);
    if (!switch_integer(key.type) && key.type != J_STRING) JERR(id, "invalid Java switch type");
    expect(')'); expect('{');
    size_t mark = j.out->len;
    OUT("%s js%d = %s;\n", ctype(key.type), id, key.code);
    if (key.type == J_STRING)
        OUT("if (!js%d) { je = %d; jmessage = \"null switch selector\"; %s }\n", id, J_NULL, propagate());
    OUT("goto jtest%d;\n", id);
    while (!take('}')) {
        int arm = j.pos;
        if (take(K_DEFAULT)) {
            if (fallback) JERR(arm, "duplicate Java default");
            fallback = arm;
        } else {
            expect(K_CASE);
            do {
                j.case_label = true;
                JValue v = expression(1);
                j.case_label = false;
                if (key.type == J_STRING ? v.type != J_STRING : !switch_integer(v.type))
                    JERR(arm, "incompatible Java case label");
                const char *test = key.type == J_STRING ? format("!strcmp(js%d, %s)", id, v.code)
                                                        : format("js%d == (%s)", id, v.code);
                for (int i = first; i < j.ncase; i++)
                    if (!strcmp(test, cases[i].test)) JERR(arm, "duplicate Java case");
                cases[j.ncase++] = (JCase){arm, test};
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
                OUT("%s;\n", expression(1).code);
                expect(';');
            }
            OUT("goto jbreak%d;\n", id);
            j.nlocal = saved;
        } else {
            while (!at(j.pos, K_CASE) && !at(j.pos, K_DEFAULT) && !at(j.pos, '}')) statement();
        }
    }
    OUT("goto jbreak%d; jtest%d: ;\n", id, id);
    for (int i = first; i < j.ncase; i++) OUT("if (%s) goto jcase%d;\n", cases[i].test, cases[i].arm);
    if (fallback) OUT("goto jcase%d;\n", fallback);
    j.ncase = first;
    j.nlocal = saved;
    if (!as_value) return value(J_VOID, NULL);
    if (!fallback || result == J_UNKNOWN) JERR(id, "switch expression needs a default and a value");
    /* Keep evaluation inside the enclosing expression (including short-circuit
     * operands). The result type becomes known only after the last rule. */
    const char *code = format("({ %s jr%d; %s jbreak%d: ; jr%d; })",
                              ctype(result), id, j.out->data + mark, id, id);
    j.out->len = mark;
    j.out->data[mark] = 0;
    return value(result, code);
}
