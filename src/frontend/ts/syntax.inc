/* The native frontend resolves names and emits IR as it consumes expressions.
 * Syntax checking uses the same lexer, types, module clauses and precedence
 * table, but walks every body without creating bindings or runtime values. */
static void syntax_statement(TsParser *p);
static void syntax_class(TsParser *p, bool optional_name);
static bool syntax_expr(TsParser *p, int min_prec);

static int peek_kind(TsParser *p) {
    TsLexer next = p->lex;
    advance(&next);
    return next.token.kind;
}

static bool line_break(TsParser *p) {
    return p->lex.previous_line != p->lex.token.line;
}

static void syntax_end(TsParser *p) {
    if (!take(p, ';') && p->lex.token.kind && p->lex.token.kind != '}' && !line_break(p))
        ts_die(p->lex.token.line, "expected ';' after statement");
}

static void syntax_property(TsParser *p) {
    if (p->lex.token.kind != TS_NAME && !name_start(*p->lex.token.text.ptr))
        ts_die(p->lex.token.line, "expected a property name");
    advance(&p->lex);
}

static void syntax_key(TsParser *p) {
    if (take(p, '[')) {
        syntax_expr(p, 1);
        expect(p, ']', "']' after property key");
    } else if (!take(p, TS_STRING) && !take(p, TS_NUM)) {
        syntax_property(p);
    }
}

static void syntax_annotation(TsParser *p, bool allow_void) {
    if (take(p, ':')) parse_type(p, allow_void, false, false);
}

/* Patterns occur in declarations, arrow heads, catch clauses and for-of. */
static void syntax_binding(TsParser *p) {
    bool object = take(p, '{');
    if (!object && !take(p, '[')) {
        name_token(p);
        return;
    }
    enter(p);
    int end = object ? '}' : ']';
    while (p->lex.token.kind != end) {
        if (!object && take(p, ',')) continue;
        bool rest = take(p, TS_SPREAD);
        if (object && !rest) {
            int key = p->lex.token.kind;
            syntax_key(p);
            if (take(p, ':')) syntax_binding(p);
            else if (key != TS_NAME) ts_die(p->lex.token.line, "expected a binding after property");
        } else {
            syntax_binding(p);
        }
        if (rest) break;
        if (take(p, '=')) syntax_expr(p, 1);
        if (!take(p, ',')) break;
    }
    expect(p, end, "end of binding pattern");
    p->depth--;
}

static void syntax_type_parameters(TsParser *p) {
    type_parameters(p, false);
}

static void syntax_parameter_list(TsParser *p, bool constructor) {
    syntax_type_parameters(p);
    expect(p, '(', "'(' before parameters");
    while (p->lex.token.kind != ')') {
        bool rest = take(p, TS_SPREAD);
        if (constructor && !rest) class_modifiers(p);
        syntax_binding(p);
        take(p, '?');
        syntax_annotation(p, false);
        if (rest) break;
        if (take(p, '=')) syntax_expr(p, 1);
        if (!take(p, ',')) break;
    }
    expect(p, ')', "')' after parameters");
    syntax_annotation(p, true);
}

static void syntax_parameters(TsParser *p) {
    syntax_parameter_list(p, false);
}

static void syntax_members(TsParser *p) {
    enter(p);
    expect(p, '{', "'{' before type members");
    while (!take(p, '}')) {
        bool modifier = take(p, '-') || take(p, '+');
        if (modifier) expect_word(p, "readonly");
        else take_word(p, CF_STR_LIT("readonly"));
        if (take(p, '[')) {
            name_token(p);
            bool mapped = take(p, TS_IN);
            if (!mapped) expect(p, ':', "':' before index type");
            parse_type(p, false, false, false);
            if (mapped && take_word(p, CF_STR_LIT("as"))) parse_type(p, false, false, false);
            expect(p, ']', "']' after index signature");
            if (mapped) {
                if (take(p, '-') || take(p, '+')) expect(p, '?', "'?' after mapped modifier");
                else take(p, '?');
            }
        } else {
            syntax_key(p);
            take(p, '?');
        }
        if (p->lex.token.kind == '(' || p->lex.token.kind == '<') syntax_parameters(p);
        else syntax_annotation(p, false);
        if (!take(p, ',')) syntax_end(p);
    }
    p->depth--;
}

static void syntax_list(TsParser *p, int end) {
    while (p->lex.token.kind != end) {
        if (end == ']' && take(p, ',')) continue;
        take(p, TS_SPREAD);
        syntax_expr(p, 1);
        if (!take(p, ',')) break;
    }
    expect(p, end, end == ')' ? "')' after arguments" : "']' after array literal");
}

static void syntax_method(TsParser *p, bool constructor, bool generator) {
    bool outer = p->generator_body;
    p->generator_body = false;
    syntax_parameter_list(p, constructor);
    p->generator_body = generator;
    syntax_block(p);
    p->generator_body = outer;
}

static void syntax_object(TsParser *p) {
    while (p->lex.token.kind != '}') {
        if (take(p, TS_SPREAD)) {
            syntax_expr(p, 1);
        } else {
            if (peek_kind(p) == '*' && take_word(p, CF_STR_LIT("async")) && line_break(p))
                ts_die(p->lex.token.line, "line break before generator method");
            bool generator = take(p, '*');
            int key = p->lex.token.kind;
            bool accessor = cf_str_eq(p->lex.token.text, CF_STR_LIT("get")) ||
                            cf_str_eq(p->lex.token.text, CF_STR_LIT("set"));
            syntax_key(p);
            if (generator) syntax_method(p, false, true);
            else if (accessor && p->lex.token.kind != '(' && p->lex.token.kind != ':' &&
                p->lex.token.kind != ',' && p->lex.token.kind != '}') {
                syntax_key(p);
                syntax_method(p, false, false);
            } else if (take(p, ':')) syntax_expr(p, 1);
            else if (p->lex.token.kind == '(') {
                syntax_method(p, false, false);
            } else if (key != TS_NAME && key != TS_CONSOLE && key != TS_UNDEFINED) {
                ts_die(p->lex.token.line, "expected ':' after property name");
            }
        }
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after object literal");
}

static void syntax_function(TsParser *p, bool optional_name) {
    bool generator = take(p, '*');
    if (!optional_name || p->lex.token.kind == TS_NAME) name_token(p);
    if (p->hoists) {
        skip_parameters_and_body(p);
        return;
    }
    syntax_method(p, false, generator);
}

static void syntax_arrow_body(TsParser *p) {
    if (line_break(p)) ts_die(p->lex.token.line, "line break before arrow");
    expect(p, TS_ARROW, "'=>' after arrow parameters");
    if (p->lex.token.kind == '{' && p->hoists) skip_body(p);
    else if (p->lex.token.kind == '{') syntax_block(p);
    else syntax_expr(p, 1);
}

/* Parenthesized expressions and arrow parameters share a prefix. Look ahead
 * only for the closing delimiter, then parse the chosen production in full. */
static bool arrow_head(TsLexer lex) {
    if (lex.token.kind == TS_NAME) {
        advance(&lex);
        return lex.token.kind == TS_ARROW;
    }
    if (lex.token.kind == '<' && !generic_parameters_ahead(&lex)) return false;
    if (lex.token.kind != '(') return false;
    unsigned depth = 1;
    advance(&lex);
    if (lex.token.kind != TS_NAME && lex.token.kind != ')' && lex.token.kind != '{' &&
        lex.token.kind != '[' && lex.token.kind != TS_SPREAD) return false;
    while (lex.token.kind) {
        int kind = lex.token.kind;
        if (kind == '(') depth++;
        if (kind == ')' && !--depth) {
            advance(&lex);
            /* A colon here may also belong to a surrounding ternary. */
            if (lex.token.kind == ':') {
                advance(&lex);
                unsigned braces = 0, angles = 0, brackets = 0, parens = 0;
                while (lex.token.kind) {
                    int k = lex.token.kind;
                    if (k == '(') parens++;
                    else if (parens) parens -= k == ')';
                    else if (k == '{') braces++;
                    else if (braces) braces -= k == '}';
                    else if (k == '[') brackets++;
                    else if (k == ']' && brackets) brackets--;
                    else if (k == '<') angles++;
                    else if (k == '>' || k == TS_SHR || k == TS_USHR) {
                        if (angles < lex.token.text.len) return false;
                        angles -= lex.token.text.len;
                    } else if (k == ',' && !angles && !brackets) break;
                    else if (k != TS_NAME && k != TS_VOID && k != '.' && k != TS_UNDEFINED &&
                             k != TS_NULL && k != TS_STRING && k != TS_NUM && k != TS_TRUE &&
                             k != TS_FALSE && k != TS_TYPEOF && k != '|' && k != '&' && k != ',') break;
                    advance(&lex);
                }
            }
            return lex.token.kind == TS_ARROW;
        }
        advance(&lex);
    }
    return false;
}

/* Separators in argument and declarator lists must stay with their caller. */
static bool syntax_sequence(TsParser *p) {
    bool target = syntax_expr(p, 1);
    while (take(p, ',')) {
        syntax_expr(p, 1);
        target = false;
    }
    return target;
}

static bool syntax_primary(TsParser *p, int min_prec) {
    TsToken start = p->lex.token;
    if (min_prec == 1 && start.kind == TS_NAME && cf_str_eq(start.text, CF_STR_LIT("async"))) {
        TsLexer next = p->lex;
        advance(&next);
        if (next.token.line == start.line && (next.token.kind == TS_FUNCTION || arrow_head(next)))
            p->lex = next;
    }
    if (min_prec == 1 && arrow_head(p->lex)) {
        bool outer = p->generator_body;
        p->generator_body = false;
        if (!take(p, TS_NAME)) syntax_parameters(p);
        syntax_arrow_body(p);
        p->generator_body = outer;
        return false;
    }
    if (take(p, '<')) {
        assertion_type(p);
        syntax_expr(p, PREC_UNARY);
        return false;
    }
    if (p->registering && (p->lex.token.kind == TS_NAME || p->lex.token.kind == TS_IMPORT)) record_reference(p);
    if (take(p, TS_NAME) || take(p, TS_CONSOLE)) return true;
    if (take(p, TS_THIS) || take(p, TS_SUPER) || take(p, TS_STRING) || take(p, TS_NUM) ||
        take(p, TS_BIGINT) || take(p, TS_NULL) ||
        take(p, TS_UNDEFINED) || take(p, TS_TRUE) || take(p, TS_FALSE)) return false;
    if (take(p, '(')) {
        bool target = syntax_sequence(p);
        expect(p, ')', "')' after expression");
        return target;
    }
    if (take(p, TS_CLASS)) syntax_class(p, true);
    else if (take(p, TS_FUNCTION)) syntax_function(p, true);
    else if (take(p, '{')) syntax_object(p);
    else if (take(p, '[')) syntax_list(p, ']');
    else if (take(p, TS_IMPORT)) {
        expect(p, '(', "'(' after import");
        syntax_expr(p, 1);
        expect(p, ')', "')' after import path");
    } else if (p->lex.token.kind == TS_REGEXP || p->lex.token.kind == '/') {
        syntax_regexp(&p->lex);
    } else if (take(p, TS_TEMPLATE_HEAD)) {
        do { syntax_expr(p, 1); } while (take(p, TS_TEMPLATE_MIDDLE));
        expect(p, TS_TEMPLATE_END, "'}' after interpolation");
    } else if (take(p, TS_TEMPLATE_END)) {
        if (*start.text.ptr == '}') ts_die(start.line, "expected a template expression");
    } else if (take(p, TS_NEW)) {
        int kind = collection_kind(p->lex.token.text);
        if (kind >= 0) {
            name_token(p);
            collection_type_arguments(p, kind);
        } else if (p->lex.token.kind == TS_NAME && peek_kind(p) == '<') {
            advance(&p->lex);
            erased_type_arguments(p);
        } else syntax_expr(p, PREC_UNARY);
    } else if (take(p, TS_INC) || take(p, TS_DEC)) {
        if (!syntax_expr(p, PREC_UNARY)) ts_die(start.line, "invalid update target");
    } else if (take(p, TS_AWAIT) || take(p, TS_DELETE) || take(p, TS_TYPEOF) ||
               take(p, TS_VOID) || take(p, '!') || take(p, '-') || take(p, '+') || take(p, '~')) {
        syntax_expr(p, PREC_UNARY);
    } else {
        ts_die(start.line, "expected an expression, got '%.*s'", CF_STR_FMT(start.text));
    }
    return false;
}

/* Return whether the expression is an assignment target. Calls may follow
 * arbitrary expressions, including a computed property or a non-null assertion. */
static bool syntax_expr(TsParser *p, int min_prec) {
    enter(p);
    int first = p->lex.token.kind;
    if (min_prec == 1 && take(p, TS_YIELD)) {
        if (!p->generator_body) ts_die(p->lex.previous_line, "yield outside a generator");
        int next = p->lex.token.kind;
        if (!line_break(p) && next && next != ';' && next != '}' && next != ')' &&
            next != ']' && next != ',' && next != ':' && next != TS_TEMPLATE_MIDDLE &&
            !(next == TS_TEMPLATE_END && *p->lex.token.text.ptr == '}')) {
            take(p, '*');
            syntax_expr(p, 1);
        }
        p->depth--;
        return false;
    }
    bool pattern = min_prec == 1 && assignment_pattern(p->lex);
    bool target = syntax_primary(p, min_prec) || pattern, chain = false;
    for (;;) {
        bool optional = take(p, TS_OPTIONAL);
        chain |= optional;
        call_type_arguments(p);
        if (take(p, '(')) {
            syntax_list(p, ')');
            target = false;
        } else if (take(p, '[')) {
            syntax_sequence(p);
            expect(p, ']', "']' after index");
            target = !chain;
        } else if (optional || take(p, '.')) {
            syntax_property(p);
            target = !chain;
        } else if (!line_break(p) && take(p, '!')) {
            continue;
        } else break;
    }
    if (!line_break(p) && (take(p, TS_INC) || take(p, TS_DEC))) {
        if (!target) ts_die(p->lex.token.line, "invalid update target");
        target = false;
    }
    int logical = 0;
    for (;;) {
        if (min_prec <= PREC_RELATION && (take_word(p, CF_STR_LIT("as")) || take_word(p, CF_STR_LIT("satisfies")))) {
            if (!take(p, TS_CONST)) parse_type(p, false, false, false);
            target = false;
            continue;
        }
        int op = binary_kind(p);
        int prec = op == TS_INSTANCEOF || op == TS_IN ? PREC_RELATION :
                   op == TS_LOOSE_EQ || op == TS_LOOSE_NE ? PREC_EQUAL : precedence(op);
        if (prec < min_prec) break;
        if (prec <= 2) {
            if (logical && (logical == TS_NULLISH) != (op == TS_NULLISH))
                ts_die(p->lex.token.line, "parenthesize mixed nullish and logical operators");
            logical = op;
        }
        advance_binary(p, op);
        syntax_expr(p, op == TS_NULLISH ? 3 : right_precedence(prec, first, p->lex.previous_line));
        target = false;
    }
    if (min_prec == 1) {
        if (take(p, '?')) {
            syntax_expr(p, 1);
            expect(p, ':', "':' after conditional arm");
            syntax_expr(p, 1);
            target = false;
        } else if (take(p, '=') || take(p, TS_COMPOUND) || take(p, TS_LOGICAL_ASSIGN)) {
            if (!target) ts_die(p->lex.token.line, "invalid assignment target");
            syntax_expr(p, 1);
            target = false;
        }
    }
    p->depth--;
    return target;
}

static void syntax_block(TsParser *p) {
    if (p->hoists) p->hoists->depth++;
    expect(p, '{', "'{' before block");
    while (!take(p, '}')) {
        if (!p->lex.token.kind) ts_die(p->lex.token.line, "expected '}' after block");
        syntax_statement(p);
    }
    if (p->hoists) p->hoists->depth--;
}

static void syntax_condition(TsParser *p) {
    expect(p, '(', "'(' before condition");
    syntax_sequence(p);
    expect(p, ')', "')' after condition");
}

static bool syntax_variables(TsParser *p, bool loop) {
    bool hoist = p->hoists && (p->lex.token.kind == TS_VAR || (!loop && p->hoists->depth == 1 &&
                 p->has_closures && js_class_file(files[p->file].path)));
    bool constant = take(p, TS_CONST);
    if (!constant && !take(p, TS_LET) && !take(p, TS_VAR)) return false;
    bool first = true;
    do {
        bool pattern = p->lex.token.kind == '{' || p->lex.token.kind == '[';
        if (hoist && !pattern) hoist_variable(p, p->lex.token);
        syntax_binding(p);
        if (!constant && !pattern) definite_assignment(p);
        syntax_annotation(p, false);
        if (loop && first && (take_word(p, CF_STR_LIT("of")) || take(p, TS_IN))) {
            syntax_expr(p, 1);
            expect(p, ')', "')' after iteration source");
            return true;
        }
        if (take(p, '=')) syntax_expr(p, 1);
        else if (constant || pattern) ts_die(p->lex.token.line, "expected an initializer");
        first = false;
    } while (take(p, ','));
    if (!loop) syntax_end(p);
    return false;
}

static void syntax_for(TsParser *p) {
    bool async = take(p, TS_AWAIT);
    expect(p, '(', "'(' after for");
    if (async) {
        if (!take(p, TS_CONST) && !take(p, TS_LET)) take(p, TS_VAR);
        syntax_binding(p);
        expect_word(p, "of");
        syntax_expr(p, 1);
        expect(p, ')', "')' after async iteration source");
        return;
    }
    if (p->lex.token.kind == TS_CONST || p->lex.token.kind == TS_LET || p->lex.token.kind == TS_VAR) {
        if (syntax_variables(p, true)) return;
    } else if (p->lex.token.kind != ';') {
        if (p->lex.token.kind == TS_NAME && peek_kind(p) == TS_IN) {
            syntax_sequence(p);
            expect(p, ')', "')' after iteration source");
            return;
        }
        syntax_sequence(p);
    }
    expect(p, ';', "';' after for initializer");
    if (p->lex.token.kind != ';') syntax_sequence(p);
    expect(p, ';', "';' after for condition");
    if (p->lex.token.kind != ')') syntax_sequence(p);
    expect(p, ')', "')' after for loop");
}

static void syntax_try(TsParser *p) {
    p->has_handlers = true;
    syntax_block(p);
    bool caught = take(p, TS_CATCH);
    if (caught) {
        if (take(p, '(')) {
            syntax_binding(p);
            syntax_annotation(p, false);
            expect(p, ')', "')' after catch binding");
        }
        syntax_block(p);
    }
    if (take(p, TS_FINALLY)) syntax_block(p);
    else if (!caught) ts_die(p->lex.token.line, "expected catch or finally");
}

static void syntax_switch(TsParser *p) {
    syntax_condition(p);
    expect(p, '{', "'{' before switch clauses");
    bool fallback = false;
    while (!take(p, '}')) {
        if (take(p, TS_CASE)) syntax_expr(p, 1);
        else if (!fallback && take(p, TS_DEFAULT)) fallback = true;
        else ts_die(p->lex.token.line, "expected case or default");
        expect(p, ':', "':' after case");
        while (p->lex.token.kind != '}' && p->lex.token.kind != TS_CASE &&
               p->lex.token.kind != TS_DEFAULT) syntax_statement(p);
    }
}

static void syntax_class(TsParser *p, bool optional_name) {
    if (!optional_name || p->lex.token.kind == TS_NAME) name_token(p);
    syntax_type_parameters(p);
    if (take(p, TS_EXTENDS)) {
        int kind = collection_kind(p->lex.token.text);
        if (kind >= 0 && peek_kind(p) == '<') {
            advance(&p->lex);
            collection_type_arguments(p, kind);
        } else if (p->lex.token.kind == TS_NAME && peek_kind(p) == '<') {
            advance(&p->lex);
            erased_type_arguments(p);
        } else syntax_expr(p, 1);
    }
    class_implements(p);
    expect(p, '{', "'{' before class members");
    while (!take(p, '}')) {
        if (take(p, ';')) continue;
        class_modifiers(p);
        if (erased_member(p)) continue;
        if (cf_str_eq(p->lex.token.text, CF_STR_LIT("static")) && (peek_kind(p) == TS_NAME || peek_kind(p) == '*')) {
            advance(&p->lex);
            class_modifiers(p);
        }
        if (p->lex.token.kind == TS_NAME && peek_kind(p) != '(')
            take_word(p, CF_STR_LIT("async"));
        bool generator = take(p, '*');
        if (peek_kind(p) == TS_NAME && (cf_str_eq(p->lex.token.text, CF_STR_LIT("get")) ||
                                       cf_str_eq(p->lex.token.text, CF_STR_LIT("set")))) advance(&p->lex);
        bool constructor = cf_str_eq(p->lex.token.text, CF_STR_LIT("constructor"));
        syntax_key(p);
        if (!take(p, '?')) take(p, '!');
        if (generator || p->lex.token.kind == '(' || p->lex.token.kind == '<') {
            if (constructor && generator) ts_die(p->lex.token.line, "constructor cannot be a generator");
            syntax_method(p, constructor, generator);
        } else {
            syntax_annotation(p, false);
            if (take(p, '=')) syntax_expr(p, 1);
            syntax_end(p);
        }
    }
}

static void syntax_declaration(TsParser *p, bool exported, bool ambient);

static void syntax_ambient_block(TsParser *p) {
    enter(p);
    expect(p, '{', "'{' before ambient declarations");
    while (!take(p, '}')) syntax_declaration(p, take(p, TS_EXPORT), true);
    p->depth--;
}

static void syntax_declaration(TsParser *p, bool exported, bool ambient) {
    if (exported && export_clause(p)) return;
    bool def = exported && take(p, TS_DEFAULT);
    ambient = take_word(p, CF_STR_LIT("declare")) || ambient;
    if (p->lex.token.kind == TS_NAME && peek_kind(p) == TS_CLASS)
        take_word(p, CF_STR_LIT("abstract"));
    if (p->lex.token.kind == TS_NAME && peek_kind(p) == TS_FUNCTION)
        take_word(p, CF_STR_LIT("async"));
    if (ambient && take_word(p, CF_STR_LIT("module"))) {
        string_text(p, "an ambient module name");
        if (p->lex.token.kind == '{') syntax_ambient_block(p);
        else syntax_end(p);
    } else if (ambient && take_word(p, CF_STR_LIT("global"))) {
        syntax_ambient_block(p);
    } else if (take(p, TS_FUNCTION)) {
        if (ambient) {
            name_token(p);
            syntax_parameters(p);
            syntax_end(p);
        } else {
            TsLexer head = p->lex;
            if (!def && p->lex.token.kind == TS_NAME) {
                TsToken name = name_token(p);
                if (take_overload(p, name)) return;
                p->lex = head;
            }
            syntax_function(p, def);
        }
    } else if (take(p, TS_CLASS)) syntax_class(p, def);
    else if (!def && p->lex.token.kind == TS_NAME && peek_kind(p) == TS_NAME &&
             take_word(p, CF_STR_LIT("namespace"))) register_namespace(p, exported);
    else if (def) {
        syntax_expr(p, 1);
        syntax_end(p);
    } else if (take(p, TS_INTERFACE)) {
        name_token(p);
        syntax_type_parameters(p);
        if (take(p, TS_EXTENDS)) {
            do { parse_type(p, false, false, false); } while (take(p, ','));
        }
        syntax_members(p);
    } else if (p->lex.token.kind == TS_NAME && peek_kind(p) == TS_NAME &&
               take_word(p, CF_STR_LIT("type"))) {
        name_token(p);
        syntax_type_parameters(p);
        expect(p, '=', "'=' in type alias");
        parse_type(p, true, false, false);
        syntax_end(p);
    } else if (take(p, TS_ENUM)) {
        name_token(p);
        expect(p, '{', "'{' before enum members");
        while (p->lex.token.kind != '}') {
            syntax_key(p);
            if (take(p, '=')) syntax_expr(p, 1);
            if (!take(p, ',')) break;
        }
        expect(p, '}', "'}' after enum members");
    } else if (ambient) {
        if (!take(p, TS_VAR) && !take(p, TS_CONST)) expect(p, TS_LET, "an ambient declaration");
        name_token(p);
        syntax_annotation(p, false);
        syntax_end(p);
    } else if (p->lex.token.kind == TS_CONST || p->lex.token.kind == TS_LET || p->lex.token.kind == TS_VAR) {
        syntax_variables(p, false);
    } else {
        if (exported) ts_die(p->lex.token.line, "expected an export declaration");
        syntax_sequence(p);
        syntax_end(p);
    }
}

static void syntax_statement(TsParser *p) {
    enter(p);
    int kind = p->lex.token.kind;
    if (kind == '{') syntax_block(p);
    else if (kind == TS_FUNCTION && p->hoists) {
        TsLexer start = p->lex;
        advance(&p->lex);
        take(p, '*');
        TsToken name = name_token(p);
        if (js_class_file(files[p->file].path)) {
            hoist_variable(p, name);
            record_local_function(p, start);
        }
        skip_parameters_and_body(p);
    } else if (take(p, TS_IF)) {
        syntax_condition(p);
        syntax_statement(p);
        if (take(p, TS_ELSE)) syntax_statement(p);
    } else if (take(p, TS_FOR)) {
        syntax_for(p);
        syntax_statement(p);
    } else if (take(p, TS_WHILE)) {
        syntax_condition(p);
        syntax_statement(p);
    } else if (take(p, TS_DO)) {
        syntax_statement(p);
        expect(p, TS_WHILE, "'while' after do body");
        syntax_condition(p);
        syntax_end(p);
    } else if (take(p, TS_SWITCH)) syntax_switch(p);
    else if (take(p, TS_TRY)) syntax_try(p);
    else if (take(p, TS_RETURN) || take(p, TS_THROW)) {
        if (kind == TS_THROW && line_break(p))
            ts_die(p->lex.previous_line, "line break after throw");
        if (kind == TS_THROW || (!line_break(p) && p->lex.token.kind &&
            p->lex.token.kind != ';' && p->lex.token.kind != '}')) syntax_sequence(p);
        syntax_end(p);
    } else if (take(p, TS_BREAK) || take(p, TS_CONTINUE)) syntax_end(p);
    else if (!take(p, ';')) syntax_declaration(p, false, false);
    p->depth--;
}

void ts_parse_file(const char *source, const char *path) {
    TsParser p = {.syntax_only = true, .lex = {.token.line = 1, .next = source}};
    g_cf.diagnostic_file = path;
    cf_micro_diag_set_source("TypeScript", path, source);
    advance(&p.lex);
    while (p.lex.token.kind) {
        if (p.lex.token.kind == TS_IMPORT && peek_kind(&p) != '(') {
            advance(&p.lex);
            if (take(&p, TS_STRING)) syntax_end(&p);
            else register_import(&p);
        } else if (take(&p, TS_EXPORT)) {
            syntax_declaration(&p, true, false);
        } else {
            syntax_statement(&p);
        }
    }
    g_cf.diagnostic_file = NULL;
}
