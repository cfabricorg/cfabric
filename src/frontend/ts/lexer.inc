/* Tokenization and shared token consumers. */
static bool digit(char c) { return c >= '0' && c <= '9'; }

static bool name_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

static int keyword(CfStr name) {
    static const struct { CfStr text; int kind; } words[] = {
        {CF_STR_INIT("function"), TS_FUNCTION}, {CF_STR_INIT("export"), TS_EXPORT},
        {CF_STR_INIT("let"), TS_LET}, {CF_STR_INIT("const"), TS_CONST},
        {CF_STR_INIT("return"), TS_RETURN}, {CF_STR_INIT("if"), TS_IF},
        {CF_STR_INIT("else"), TS_ELSE}, {CF_STR_INIT("while"), TS_WHILE},
        {CF_STR_INIT("true"), TS_TRUE}, {CF_STR_INIT("false"), TS_FALSE},
        {CF_STR_INIT("null"), TS_NULL}, {CF_STR_INIT("undefined"), TS_UNDEFINED},
        {CF_STR_INIT("void"), TS_VOID}, {CF_STR_INIT("console"), TS_CONSOLE},
        {CF_STR_INIT("import"), TS_IMPORT}, {CF_STR_INIT("interface"), TS_INTERFACE},
        {CF_STR_INIT("extends"), TS_EXTENDS}, {CF_STR_INIT("default"), TS_DEFAULT},
        {CF_STR_INIT("for"), TS_FOR}, {CF_STR_INIT("break"), TS_BREAK},
        {CF_STR_INIT("continue"), TS_CONTINUE},
        {CF_STR_INIT("typeof"), TS_TYPEOF},
        {CF_STR_INIT("throw"), TS_THROW}, {CF_STR_INIT("new"), TS_NEW},
        {CF_STR_INIT("enum"), TS_ENUM},
        {CF_STR_INIT("switch"), TS_SWITCH}, {CF_STR_INIT("case"), TS_CASE},
        {CF_STR_INIT("var"), TS_VAR}, {CF_STR_INIT("class"), TS_CLASS},
        {CF_STR_INIT("this"), TS_THIS}, {CF_STR_INIT("super"), TS_SUPER}, {CF_STR_INIT("try"), TS_TRY},
        {CF_STR_INIT("catch"), TS_CATCH}, {CF_STR_INIT("finally"), TS_FINALLY},
        {CF_STR_INIT("do"), TS_DO}, {CF_STR_INIT("await"), TS_AWAIT},
        {CF_STR_INIT("yield"), TS_YIELD},
        {CF_STR_INIT("delete"), TS_DELETE}, {CF_STR_INIT("instanceof"), TS_INSTANCEOF},
        {CF_STR_INIT("in"), TS_IN},
    };
    static const char *const reserved[] = {
        "debugger", "implements", "package", "private",
        "protected", "public", "static", "with",
    };
    for (size_t i = 0; i < sizeof(words) / sizeof(*words); i++)
        if (cf_str_eq(name, words[i].text)) return words[i].kind;
    for (size_t i = 0; i < sizeof(reserved) / sizeof(*reserved); i++)
        if (cf_str_eq(name, cf_str_cstr(reserved[i]))) return TS_UNSUPPORTED;
    return TS_NAME;
}

static const char *scan_digits(const char *s, unsigned radix, int line) {
    while (bi_digit(*s) < radix) {
        s++;
        if (*s == '_' && bi_digit(*++s) >= radix)
            ts_die(line, "invalid digit separator");
    }
    return s;
}

static int precedence(int kind);

/* Scan the whole literal wherever an operand is expected. Lookahead passes
 * must never interpret quotes, delimiters or digits inside a regexp as code. */
static bool regexp_after(int kind) {
    return kind == '(' || kind == '[' || kind == '{' || kind == ',' ||
           kind == ':' || kind == ';' || kind == '=' || kind == '?' ||
           kind == '~' || kind == TS_ARROW || kind == TS_RETURN || kind == TS_AWAIT ||
           kind == TS_THROW || kind == TS_YIELD || kind == TS_CASE || kind == TS_ELSE ||
           kind == TS_TYPEOF || kind == TS_VOID || kind == TS_SPREAD || kind == TS_COMPOUND ||
           kind == TS_LOGICAL_ASSIGN || kind == TS_TEMPLATE_HEAD || kind == TS_TEMPLATE_MIDDLE ||
           precedence(kind);
}

static const char *scan_regexp(const char *s, int line) {
    bool in_class = false;
    while (*s && *s != '\r' && *s != '\n') {
        if (*s == '\\') {
            s++;
            if (!*s || *s == '\r' || *s == '\n') break;
        } else if (*s == '[') {
            in_class = true;
        } else if (*s == ']') {
            in_class = false;
        } else if (*s == '/' && !in_class) {
            s++;
            while (name_start(*s)) s++;
            return s;
        }
        s++;
    }
    ts_die(line, "unterminated regular expression");
}

static void advance(TsLexer *lex) {
    static const struct { CfStr text; int kind; } operators[] = {
        {CF_STR_INIT("=>"), TS_ARROW}, {CF_STR_INIT("..."), TS_SPREAD},
        {CF_STR_INIT("?" "?="), TS_LOGICAL_ASSIGN},
        {CF_STR_INIT("||="), TS_LOGICAL_ASSIGN}, {CF_STR_INIT("&&="), TS_LOGICAL_ASSIGN},
        {CF_STR_INIT("==="), TS_EQ}, {CF_STR_INIT("!=="), TS_NE},
        {CF_STR_INIT("=="), TS_LOOSE_EQ}, {CF_STR_INIT("!="), TS_LOOSE_NE},
        {CF_STR_INIT("<="), TS_LE}, {CF_STR_INIT(">="), TS_GE},
        {CF_STR_INIT("&&"), TS_AND}, {CF_STR_INIT("||"), TS_OR},
        {CF_STR_INIT("++"), TS_INC}, {CF_STR_INIT("--"), TS_DEC},
        {CF_STR_INIT("+="), TS_COMPOUND}, {CF_STR_INIT("-="), TS_COMPOUND},
        {CF_STR_INIT("*="), TS_COMPOUND}, {CF_STR_INIT("/="), TS_COMPOUND},
        {CF_STR_INIT("%="), TS_COMPOUND}, {CF_STR_INIT("&="), TS_COMPOUND},
        {CF_STR_INIT("|="), TS_COMPOUND}, {CF_STR_INIT("^="), TS_COMPOUND},
        {CF_STR_INIT("<<="), TS_COMPOUND}, {CF_STR_INIT(">>="), TS_COMPOUND},
        {CF_STR_INIT(">>>="), TS_COMPOUND},
        {CF_STR_INIT("**="), TS_COMPOUND}, {CF_STR_INIT("**"), TS_POWER},
        {CF_STR_INIT("?."), TS_OPTIONAL}, {CF_STR_INIT("??"), TS_NULLISH},
    };
    const char *s = lex->next;
    int line = lex->next_line ? lex->next_line : lex->token.line;
    lex->previous_line = line;
    if (!lex->token.text.ptr && s[0] == '#' && s[1] == '!')
        while (*s && *s != '\n' && *s != '\r') s++;
    for (;;) {
        if (isspace((unsigned char)*s)) {
            line += *s == '\n' || (*s == '\r' && s[1] != '\n');
            s++;
        } else if (s[0] == '/' && s[1] == '/') {
            while (*s && *s != '\n' && *s != '\r') s++;
        } else if (s[0] == '/' && s[1] == '*') {
            int start_line = line;
            s += 2;
            while (*s && !(s[0] == '*' && s[1] == '/')) {
                line += *s == '\n' || (*s == '\r' && s[1] != '\n');
                s++;
            }
            if (!*s) ts_die(start_line, "unterminated block comment");
            s += 2;
        } else {
            break;
        }
    }

    const char *start = s;
    int kind = (unsigned char)*s;
    int start_line = line;
    bool operand = !lex->token.kind || lex->regexp_allowed;
    bool resume = *s == '}' && lex->template_count && !lex->braces[lex->template_count - 1];
    if (*s == '`' || resume) {
        /* Each fragment has one delimiter at either end for decode_literal.
         * Keep interpolation braces out of the function-body scanner. */
        s++;
        if (resume) lex->template_count--;
        while (*s && *s != '`' && !(s[0] == '$' && s[1] == '{')) {
            if (*s == '\\' && s[1]) s++;
            line += *s == '\n' || (*s == '\r' && s[1] != '\n');
            s++;
        }
        if (!*s) ts_die(start_line, "unterminated template literal");
        kind = TS_TEMPLATE_END;
        if (*s++ == '$') {
            if (lex->template_count == sizeof(lex->braces) / sizeof(*lex->braces))
                ts_die(line, "template nesting limit exceeded");
            lex->braces[lex->template_count++] = 0;
            kind = resume ? TS_TEMPLATE_MIDDLE : TS_TEMPLATE_HEAD;
        }
    } else if (name_start(*s) || (*s == '#' && name_start(s[1]))) {
        do { s++; } while (name_start(*s) || digit(*s));
        kind = keyword(cf_str_between(start, s));
    } else if (*s == '\'' || *s == '"') {
        char quote = *s++;
        while (*s && *s != quote && *s != '\n' && *s != '\r') {
            if (*s == '\\' && s[1] && s[1] != '\n' && s[1] != '\r') s++;
            s++;
        }
        if (*s != quote) ts_die(line, "unterminated string literal");
        s++;
        kind = TS_STRING;
    } else if (*s == '/' && operand) {
        s = scan_regexp(s + 1, line);
        kind = TS_REGEXP;
    } else if (digit(*s) || (*s == '.' && digit(s[1]))) {
        unsigned radix = *s == '0' ? bi_prefix(s[1]) : 0;
        if (radix) {
            s += 2;
            if (bi_digit(*s) >= radix)
                ts_die(line, radix == 16 ? "expected hexadecimal digits" :
                                          "expected digits after radix prefix");
        } else {
            if (*s == '0' && (digit(s[1]) || s[1] == '_'))
                ts_die(line, "leading zero in decimal literal");
            radix = 10;
        }
        s = scan_digits(s, radix, line);
        kind = TS_NUM;
        if (*s == 'n') {
            kind = TS_BIGINT;
            s++;
        } else if (radix == 2 || radix == 8) {
            ts_die(line, "expected 'n' after BigInt digits");
        }
        if (kind == TS_NUM && radix == 10 && *s == '.') {
            s++;
            s = scan_digits(s, 10, line);
        }
        if (kind == TS_NUM && radix == 10 && (*s == 'e' || *s == 'E')) {
            s++;
            if (*s == '+' || *s == '-') s++;
            if (!digit(*s)) ts_die(line, "expected digits in decimal exponent");
            s = scan_digits(s, 10, line);
        }
        if (name_start(*s) || digit(*s))
            ts_die(line, radix == 16 ? "invalid hexadecimal literal" : "invalid numeric literal");
    } else if (*s) {
        s++;
        for (size_t i = 0; i < sizeof(operators) / sizeof(*operators); i++) {
            CfStr op = operators[i].text;
            if (strncmp(start, op.ptr, op.len) != 0) continue;
            s = start + op.len;
            kind = operators[i].kind;
            break;
        }
    }
    if (lex->template_count) {
        uint16_t *depth = &lex->braces[lex->template_count - 1];
        if (!kind) ts_die(line, "unterminated template interpolation");
        if (kind == '{' && ++*depth == 0) ts_die(line, "too many nested braces");
        if (kind == '}') (*depth)--;
    }
    /* Prefix ! expects an operand, postfix ! keeps the preceding value.
     * A keyword used as a property name also ends an expression. */
    lex->regexp_allowed = kind == '!' ? operand :
        lex->token.kind != '.' && lex->token.kind != TS_OPTIONAL && regexp_after(kind);
    lex->token = (TsToken){cf_str_between(start, s), kind, start_line};
    if (kind == TS_TEMPLATE_HEAD || kind == TS_TEMPLATE_MIDDLE) s++; /* opening brace */
    lex->next_line = line;
    lex->next = s;
}

static bool lex_take(TsLexer *lex, int kind) {
    if (lex->token.kind != kind) return false;
    advance(lex);
    return true;
}

static bool take(TsParser *p, int kind) {
    return lex_take(&p->lex, kind);
}

static void expect(TsParser *p, int kind, const char *what) {
    if (!take(p, kind)) ts_die(p->lex.token.line, "expected %s", what);
}

static TsToken name_token(TsParser *p) {
    TsToken name = p->lex.token;
    expect(p, TS_NAME, "an identifier");
    if (name.text.len >= CF_IDENT_SIZE) ts_die(name.line, "identifier too long");
    return name;
}

static TsToken member_token(TsParser *p) {
    TsToken token = p->lex.token;
    return take(p, TS_DELETE) ? token : name_token(p);
}

static void expect_word(TsParser *p, const char *word) {
    TsToken token = name_token(p);
    if (!cf_str_eq(token.text, cf_str_cstr(word))) ts_die(token.line, "expected '%s'", word);
}

static bool take_word(TsParser *p, CfStr word) {
    return p->lex.token.kind == TS_NAME && cf_str_eq(p->lex.token.text, word) && take(p, TS_NAME);
}

static CfStr string_text(TsParser *p, const char *what) {
    TsToken token = p->lex.token;
    expect(p, TS_STRING, what);
    return cf_str(token.text.ptr + 1, token.text.len - 2);
}

static void enter(TsParser *p) {
    if (++p->depth > 128) ts_die(p->lex.token.line, "nesting limit exceeded");
}

/* A slash in a statement position can also start a regexp, e.g. after if (...). */
static CfStr syntax_regexp(TsLexer *lex) {
    CfStr raw = lex->token.text;
    if (lex->token.kind == '/') {
        lex->next = scan_regexp(lex->next, lex->token.line);
        raw = cf_str_between(raw.ptr, lex->next);
        lex->regexp_allowed = false;
    }
    advance(lex);
    return raw;
}

static uint64_t capture_bit(CfStr name) {
    return UINT64_C(1) << (cf_str_hash(name) & 63);
}

static void skip_to_closing(TsParser *p, int open, int close) {
    unsigned depth = 1;
    bool closure = false;
    int prev_kind = 0;
    CfStr prev_name = {0};
    bool bracket_destr[32] = {0};
    unsigned bracket_depth = 0;
    bool last_bracket_destr = true;
    uint16_t paren_owner[32] = {0};
    unsigned paren_depth = 0;
    uint16_t closed_paren_owner = 0;
    uint64_t method_braces = 0;
    unsigned method_depth = 0;
    while (p->lex.token.kind) {
        int kind = p->lex.token.kind;
        if (p->registering && open == '{') {
            if (kind == TS_VAR) p->saw_var = true;
            if (kind == '(') {
                if (paren_depth < 32) paren_owner[paren_depth] = (uint16_t)prev_kind;
                paren_depth++;
            } else if (kind == ')') {
                if (paren_depth > 0) {
                    paren_depth--;
                    closed_paren_owner = paren_depth < 32 ? paren_owner[paren_depth] : 0;
                } else {
                    closed_paren_owner = 0;
                }
            } else if (kind == '{') {
                /* A brace after a member/literal parameter list is a
                 * shorthand method, class method or nested function body.
                 * Control statements (if/for/while/switch/catch) have their
                 * keyword as owner and are ordinary blocks. */
                bool method = prev_kind == ')' &&
                    (closed_paren_owner == TS_NAME || closed_paren_owner == TS_STRING ||
                     closed_paren_owner == TS_NUM || closed_paren_owner == ']');
                if (method) {
                    p->saw_closure = true;
                    if (depth + 1 < 64) {
                        method_braces |= UINT64_C(1) << (depth + 1);
                        method_depth++;
                    }
                }
            } else if (kind == '}') {
                if (depth < 64 && (method_braces & (UINT64_C(1) << depth))) {
                    method_braces &= ~(UINT64_C(1) << depth);
                    if (method_depth) method_depth--;
                }
            }
            if (kind == '[') {
                bool is_destr = (prev_kind != TS_NAME && prev_kind != ')' && prev_kind != ']');
                if (bracket_depth < 32) bracket_destr[bracket_depth] = is_destr;
                bracket_depth++;
            } else if (kind == ']') {
                if (bracket_depth > 0) {
                    bracket_depth--;
                    last_bracket_destr = bracket_depth < 32 ? bracket_destr[bracket_depth] : true;
                } else {
                    last_bracket_destr = true;
                }
            }
            /* A for-in or for-of target can be assigned without an '='. */
            if (kind == '=' || kind == TS_INC || kind == TS_DEC || kind == TS_COMPOUND ||
                kind == TS_LOGICAL_ASSIGN || kind == TS_FOR) {
                p->saw_write = true;
                if (kind == '=' || kind == TS_COMPOUND || kind == TS_LOGICAL_ASSIGN) {
                    if (prev_kind == TS_NAME) p->write_names |= capture_bit(prev_name);
                    else if (prev_kind == '}' || (prev_kind == ']' && last_bracket_destr))
                        p->write_names = UINT64_MAX;
                } else if ((kind == TS_INC || kind == TS_DEC) && prev_kind == TS_NAME) {
                    p->write_names |= capture_bit(prev_name);
                }
            }
            if ((prev_kind == TS_INC || prev_kind == TS_DEC) && kind == TS_NAME)
                p->write_names |= capture_bit(p->lex.token.text);
            if (kind == TS_NAME && (cf_str_eq(p->lex.token.text, CF_STR_LIT("of")) ||
                                    cf_str_eq(p->lex.token.text, CF_STR_LIT("in"))))
                p->write_names = UINT64_MAX;
            /* Overestimate callback references. An arrow or function can
             * extend to the next outer semicolon. Shorthand method bodies
             * are tracked by method_depth while their braces are open. Hash
             * collisions and missing semicolons only keep extra bindings shared. */
            if (kind == TS_ARROW || kind == TS_FUNCTION) closure = true;
            if (kind == ';' && depth == 1) closure = false;
            if (kind == TS_NAME && (closure || method_depth > 0))
                p->capture_names |= capture_bit(p->lex.token.text);
        }
        prev_kind = kind;
        if (kind == TS_NAME) prev_name = p->lex.token.text;
        if ((kind == TS_NAME || kind == TS_IMPORT) && p->registering) record_reference(p);
        if (kind == TS_TRY) p->has_handlers = true;
        if (kind == TS_AWAIT) p->saw_await = true;
        if (kind == TS_NAME && cf_str_eq(p->lex.token.text, CF_STR_LIT("arguments"))) p->saw_arguments = true;
        if (kind == TS_THIS || p->saw_arguments) p->saw_receiver = true;
        if (kind == TS_ARROW || kind == TS_FUNCTION) p->saw_closure = true;
        if (kind == open) depth++;
        if (kind == close && --depth == 0) return;
        advance(&p->lex);
    }
}

static void skip_body(TsParser *p) {
    expect(p, '{', "'{' at start of body");
    skip_to_closing(p, '{', '}');
    expect(p, '}', "'}' at end of body");
}
