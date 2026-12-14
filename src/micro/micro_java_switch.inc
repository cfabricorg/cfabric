/* Keep the tests separate from the bodies. A jump to the matching label
 * preserves colon fall-through even when default appears in the middle. */
typedef struct { int arm; const char *test; } JCase;
static JCase cases[J_TOKENS / 2];

static bool switch_integer(int type) {
    return type == J_BYTE || type == J_SHORT || type == J_CHAR || type == J_INT;
}

static void switch_statement(void) {
    int id = j.pos, saved = j.nlocal, first = j.ncase, fallback = 0, style = 0;
    expect(K_SWITCH); expect('(');
    JValue key = expression(1);
    if (!switch_integer(key.type) && key.type != J_STRING) JERR(id, "invalid Java switch type");
    expect(')'); expect('{');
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
        if (!style) style = at(j.pos, ARROW) ? ARROW : ':';
        expect(style);
        OUT("jcase%d: ;\n", arm);
        if (style == ARROW) {
            if (at(j.pos, '{') || at(j.pos, K_THROW) || named(j.pos, "System")) statement();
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
}
