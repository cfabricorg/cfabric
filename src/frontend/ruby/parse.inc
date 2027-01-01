enum {
    IDENT = 256,
    IVAR,
    NUMBER,
    EQ,
    NE,
    LE,
    GE,
    AND,
    OR,
    SHL,
    SHR,
    POW,
    DOT2,
    DOT3,
    ADD_EQ,
    SUB_EQ,
    MUL_EQ,
    DIV_EQ,
    MOD_EQ,
    ARROW,
    DEF,
    CLASS,
    IF,
    UNLESS,
    ELSIF,
    ELSE,
    THEN,
    WHILE,
    UNTIL,
    DO,
    END,
    RETURN,
    BREAK,
    NEXT,
    TRUE_K,
    FALSE_K,
    NIL_K,
    LITERAL,
    STRING,
    SYMBOL,
    INTERPOLATE,
    ARRAY,
    HASH,
    INDEX,
    CALL,
    BLOCK,
    ASSIGN,
    UNARY,
    BINARY
};
typedef struct Expr Expr;
struct Expr {
    int tag, op, line, col;
    CfStr text;
    int64_t bits;
    Expr *a, *b, *c, *next;
};

typedef struct {
    const char *next, *bol;
    int line, col, tok, depth;
    CfStr text;
} Parser;

/* Bounded scratch, reusable even after a diagnostic longjmp. */
static Expr nodes[MAX_AST];
static int used;

static Expr *ast(Parser *p, int tag) {
    if (used == MAX_AST)
        error_at(p, "syntax tree limit exceeded");
    Expr *x = &nodes[used++];
    *x = (Expr){.tag = tag, .line = p->line, .col = p->col, .text = p->text};
    return x;
}

static void lex(Parser *p) {
    const char *s = p->next;
    if (p->tok == '\n') {
        p->line++;
        p->bol = s;
    }
    while (*s == ' ' || *s == '\t' || *s == '\r')
        s++;
    if (*s == '#')
        while (*s && *s != '\n')
            s++;
    const char *begin = s;
    p->col = (int)(s - p->bol) + 1;
    p->tok = (unsigned char)*s;
    if (*s == '@' || *s == '_' || isalpha(p->tok)) {
        bool field = *s == '@';
        if (field) {
            s++;
            if (*s != '_' && !isalpha((unsigned char)*s))
                error_at(p, "expected instance variable name");
        }
        while (*s == '_' || isalnum((unsigned char)*s))
            s++;
        if (!field && (*s == '?' || (*s == '!' && s[1] != '=')))
            s++;
        p->tok = field ? IVAR : IDENT;
        static const char *const keys[] = {"def",   "class", "if",    "unless", "elsif", "else",
                                           "then",  "while", "until", "do",     "end",   "return",
                                           "break", "next",  "true",  "false",  "nil"};
        for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++)
            if (cf_str_eq(cf_str_between(begin, s), cf_str_cstr(keys[i])))
                p->tok = DEF + i;
    } else if (isdigit(p->tok)) {
        p->tok = NUMBER;
        while (isdigit((unsigned char)*s) || *s == '_')
            s++;
        if (*s == '.' && isdigit((unsigned char)s[1])) {
            s++;
            while (isdigit((unsigned char)*s) || *s == '_')
                s++;
        }
    } else if (*s) {
        s++;
        static const char *const pairs[] = {"==", "!=",  "<=", ">=", "&&", "||", "<<", ">>", "**",
                                            "..", "...", "+=", "-=", "*=", "/=", "%=", "=>"};
        for (unsigned i = 0; i < sizeof pairs / sizeof *pairs; i++) {
            if (begin[0] == pairs[i][0] && s[0] == pairs[i][1]) {
                p->tok = EQ + i;
                s++;
                if (p->tok == DOT2 && *s == '.') {
                    s++;
                    p->tok = DOT3;
                }
                break;
            }
        }
    }
    p->text = cf_str_between(begin, s);
    p->next = s;
}

static bool take(Parser *p, int tok) {
    if (p->tok != tok)
        return false;
    lex(p);
    return true;
}
static void need(Parser *p, int tok, const char *what) {
    if (!take(p, tok))
        error_at(p, "expected %s", what);
}
static void newlines(Parser *p) {
    while (take(p, '\n')) {
    }
}
static void separators(Parser *p) {
    while (take(p, '\n') || take(p, ';')) {
    }
}
static bool boundary(int tok) {
    return !tok || tok == END || tok == '}' || tok == ELSE || tok == ELSIF;
}
static bool separator(int tok) {
    return tok == '\n' || tok == ';';
}
static void enter(Parser *p) {
    if (++p->depth > MAX_DEPTH)
        error_at(p, "nesting limit exceeded");
}

static Expr *expression(Parser *p, int min);
static Expr *statements(Parser *p);
static Expr *conditional(Parser *p);

static Expr *number(Parser *p) {
    Expr *x = ast(p, LITERAL);
    char buf[128];
    size_t n = 0;
    for (size_t i = 0; i < x->text.len; i++) {
        char c = x->text.ptr[i];
        if (c == '_') {
            if (i + 1 == x->text.len || !isdigit((unsigned char)x->text.ptr[i + 1]))
                error_at(p, "invalid numeric separator");
            continue;
        }
        if (n == sizeof buf - 1)
            error_at(p, "number too long");
        buf[n++] = c;
    }
    buf[n] = 0;
    errno = 0;
    if (strchr(buf, '.')) {
        double f = strtod(buf, NULL);
        memcpy(&x->bits, &f, sizeof f);
        x->op = '.';
    } else {
        char *end;
        x->bits = strtoll(buf, &end, 0);
        if (*end)
            error_at(p, "invalid integer");
    }
    if (errno == ERANGE)
        error_at(p, "number out of range");
    lex(p);
    return x;
}

/* Return to the ordinary expression parser inside each interpolation.
 * Its closing brace belongs to the string scanner, including when nested. */
static Expr *quoted(Parser *p) {
    Expr *x = ast(p, INTERPOLATE);
    int quote = p->tok;
    const char *s = p->next;
    Expr **tail = &x->a;
    for (;;) {
        const char *start = s;
        while (*s && *s != quote && *s != '\n' && !(quote == '"' && *s == '#' && s[1] == '{')) {
            if (*s == '\\' && s[1]) {
                if (s[1] == '\n')
                    error_at(p, "line continuation in string is unsupported");
                s++;
            }
            s++;
        }
        if (!*s || *s == '\n')
            error_at(x, "unterminated string");
        if (s > start || !x->a) {
            Expr *part = ast(p, STRING);
            part->op = quote;
            part->text = cf_str_between(start, s);
            *tail = part;
            tail = &part->next;
        }
        if (*s == quote) {
            p->next = s + 1;
            lex(p);
            return x->a->next ? x : x->a;
        }
        p->next = s + 2;
        lex(p);
        *tail = expression(p, 1);
        tail = &(*tail)->next;
        if (p->tok != '}')
            error_at(p, "expected '}' in interpolation");
        s = p->next;
    }
}

static Expr *arguments(Parser *p, int close) {
    Expr *head = NULL, **tail = &head;
    if (close)
        newlines(p);
    while (!close || p->tok != close) {
        *tail = expression(p, 1);
        tail = &(*tail)->next;
        if (!take(p, ','))
            break;
        newlines(p);
    }
    if (close) {
        newlines(p);
        if (!take(p, close))
            error_at(p, "expected '%c'", close);
    }
    return head;
}

static Expr *parse_hash(Parser *p) {
    Expr *x = ast(p, HASH);
    lex(p);
    newlines(p);
    Expr **tail = &x->a;
    while (p->tok != '}') {
        Expr *key;
        if (p->tok == IDENT) {
            key = ast(p, SYMBOL);
            lex(p);
            need(p, ':', "':'");
        } else {
            key = expression(p, 1);
            need(p, ARROW, "'=>'");
        }
        *tail = key;
        newlines(p);
        key->next = expression(p, 1);
        tail = &key->next->next;
        if (!take(p, ','))
            break;
        newlines(p);
    }
    newlines(p);
    need(p, '}', "'}'");
    return x;
}

static Expr *primary(Parser *p) {
    int t = p->tok;
    Expr *x;
    switch (t) {
    case NUMBER:
        return number(p);
    case '"':
    case '\'':
        return quoted(p);
    case IDENT:
    case IVAR:
    case TRUE_K:
    case FALSE_K:
    case NIL_K:
        x = ast(p, t);
        lex(p);
        return x;
    case ':':
        lex(p);
        x = ast(p, SYMBOL);
        need(p, IDENT, "symbol name");
        return x;
    case '(':
        lex(p);
        newlines(p);
        x = expression(p, 1);
        newlines(p);
        need(p, ')', "')'");
        return x;
    case '[':
        x = ast(p, ARRAY);
        lex(p);
        x->a = arguments(p, ']');
        return x;
    case '{':
        return parse_hash(p);
    case IF:
    case UNLESS:
        return conditional(p);
    case '-':
    case '+':
    case '!':
    case '~':
        x = ast(p, UNARY);
        x->op = t;
        lex(p);
        x->a = expression(p, t == '-' ? 13 : 14);
        return x;
    default:
        error_at(p, "expected an expression");
    }
}

static int precedence(int t) {
    switch (t) {
    case '=':
    case ADD_EQ:
    case SUB_EQ:
    case MUL_EQ:
    case DIV_EQ:
    case MOD_EQ:
        return 1;
    case '?':
        return 2;
    case DOT2:
    case DOT3:
        return 3;
    case OR:
        return 4;
    case AND:
        return 5;
    case EQ:
    case NE:
        return 6;
    case '<':
    case '>':
    case LE:
    case GE:
        return 7;
    case '|':
    case '^':
        return 8;
    case '&':
        return 9;
    case SHL:
    case SHR:
        return 10;
    case '+':
    case '-':
        return 11;
    case '*':
    case '/':
    case '%':
        return 12;
    case POW:
        return 13;
    default:
        return 0;
    }
}

static Expr *postfix(Parser *p, Expr *x) {
    for (;;) {
        if (take(p, '.')) {
            newlines(p);
            Expr *call = ast(p, CALL);
            need(p, IDENT, "method name");
            call->a = x;
            if (take(p, '('))
                call->b = arguments(p, ')');
            x = call;
        } else if (x->tag == IDENT && take(p, '(')) {
            x->tag = CALL;
            x->b = arguments(p, ')');
        } else if (p->tok == '[' && (x->tag != IDENT || p->text.ptr == x->text.ptr + x->text.len)) {
            Expr *idx = ast(p, INDEX);
            lex(p);
            idx->a = x;
            idx->b = expression(p, 1);
            need(p, ']', "']'");
            x = idx;
        } else if (x->tag == CALL && x->a && !x->c && (p->tok == DO || p->tok == '{')) {
            Expr *block = ast(p, BLOCK);
            int close = p->tok == DO ? END : '}';
            lex(p);
            if (take(p, '|')) {
                block->a = ast(p, IDENT);
                if (IS(p->text, "self"))
                    error_at(p, "invalid block parameter");
                need(p, IDENT, "block parameter");
                need(p, '|', "'|'");
            }
            block->b = statements(p);
            need(p, close, close == END ? "end" : "'}'");
            x->c = block;
        } else {
            return x;
        }
    }
}

static Expr *expression(Parser *p, int min) {
    enter(p);
    Expr *x = primary(p);
    /* Command calls such as puts -1, puts [1,2], or double n. */
    if (x->tag == IDENT && p->text.ptr > x->text.ptr + x->text.len &&
        (p->tok == NUMBER || p->tok == IDENT || p->tok == IVAR || p->tok == '[' || p->tok == '(' ||
         p->tok == '"' || p->tok == '\'' || p->tok == NIL_K || p->tok == TRUE_K || p->tok == FALSE_K ||
         /* AUDIT[ORANGE] RUBY-04 (verified): rejects valid '_' symbols like puts :_a */
         (p->tok == ':' && isalpha((unsigned char)*p->next)) ||
         /* AUDIT[RED] RUBY-02 (verified): name-matches puts/print for unary command-call args */
         ((IS(x->text, "puts") || IS(x->text, "print")) &&
          (p->tok == '-' || p->tok == '!' || p->tok == '+')))) {
        x->tag = CALL;
        x->b = arguments(p, 0);
    }
    x = postfix(p, x);
    while (precedence(p->tok) >= min) {
        int op = p->tok, prec = precedence(op);
        Expr *bin = ast(p, op == '?' ? IF : prec == 1 ? ASSIGN : BINARY);
        bin->op = op;
        bin->a = x;
        lex(p);
        newlines(p);
        if (op == '?') {
            bin->b = expression(p, 1);
            need(p, ':', "':'");
            bin->c = expression(p, 2);
        } else {
            bin->b = expression(p, prec + (op != POW && prec != 1));
        }
        x = bin;
    }
    p->depth--;
    return x;
}

static Expr *conditional(Parser *p) {
    Expr *head = NULL, **arm = &head;
    do {
        Expr *x = ast(p, IF);
        *arm = x;
        arm = &x->c;
        x->op = p->tok;
        lex(p);
        x->a = expression(p, 1);
        if (!take(p, THEN) && !separator(p->tok))
            error_at(p, "expected then or newline");
        x->b = statements(p);
    } while (p->tok == ELSIF);
    if (take(p, ELSE))
        *arm = statements(p);
    need(p, END, "end");
    return head;
}

static Expr *declaration(Parser *p) {
    int kind = p->tok;
    lex(p);
    Expr *x = ast(p, kind);
    need(p, IDENT, "name");
    if (kind == DEF) {
        bool parens = take(p, '(');
        Expr **tail = &x->a;
        if (p->tok == IDENT) {
            do {
                *tail = ast(p, IDENT);
                need(p, IDENT, "parameter name");
                tail = &(*tail)->next;
            } while (take(p, ','));
        }
        if (parens)
            need(p, ')', "')'");
    }
    if (!separator(p->tok))
        error_at(p, "expected newline after declaration");
    x->b = statements(p);
    need(p, END, "end");
    return x;
}

static Expr *statement(Parser *p) {
    int t = p->tok;
    if (t == DEF || t == CLASS)
        return declaration(p);
    Expr *x;
    if (t == WHILE || t == UNTIL) {
        x = ast(p, t);
        lex(p);
        x->a = expression(p, 1);
        if (!take(p, DO) && !separator(p->tok))
            error_at(p, "expected do or newline");
        x->b = statements(p);
        need(p, END, "end");
        return x;
    }
    if (t == RETURN || t == BREAK || t == NEXT) {
        x = ast(p, t);
        lex(p);
        if (t == RETURN && !separator(p->tok) && !boundary(p->tok) && p->tok != IF && p->tok != UNLESS)
            x->a = expression(p, 1);
    } else {
        x = expression(p, 1);
    }
    if (p->tok == IF || p->tok == UNLESS) {
        Expr *guard = ast(p, IF);
        guard->op = p->tok;
        lex(p);
        guard->a = expression(p, 1);
        guard->b = x;
        return guard;
    }
    return x;
}

static Expr *statements(Parser *p) {
    enter(p);
    separators(p);
    Expr *head = NULL, **tail = &head;
    while (!boundary(p->tok)) {
        *tail = statement(p);
        tail = &(*tail)->next;
        if (!boundary(p->tok) && !separator(p->tok))
            error_at(p, "expected newline or ';'");
        separators(p);
    }
    p->depth--;
    return head;
}

static Expr *parse(const char *source) {
    used = 0;
    Parser p = {.next = source, .bol = source, .line = 1};
    lex(&p);
    Expr *root = ast(&p, DEF);
    root->b = statements(&p);
    if (p.tok)
        error_at(&p, "unexpected '%.*s'", CF_STR_FMT(p.text));
    return root;
}
