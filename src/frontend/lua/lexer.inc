/* A cursor is also a checkpoint for a specialized function body. */
enum {
    NAME = 256,
    NUMBER,
    TEXT,
    EQ,
    NE,
    LE,
    GE,
    CONCAT,
    AND,
    OR,
    NOT,
    IF,
    THEN,
    ELSE,
    ELSEIF,
    END,
    WHILE,
    FOR,
    DO,
    REPEAT,
    UNTIL,
    BREAK,
    FUNCTION,
    LOCAL,
    RETURN,
    TRUE_K,
    FALSE_K,
    NIL_K,
    IN
};
typedef struct {
    const char *next, *line_start;
    int line, col, tok;
    CfStr text;
    double num;
} Cursor;

#define error_at(c, ...) cf_micro_diag_error_at((c)->line, (c)->col, __VA_ARGS__)
#define fail(...) error_at(&p->c, __VA_ARGS__)
#define IS(s, literal) cf_str_eq((s), CF_STR_LIT(literal))

/* Lua uses the same [=*[ ... ]=*] delimiters for strings and comments. */
static size_t bracket_width(const char *s) {
    if (*s != '[')
        return 0;
    size_t i = 1;
    while (s[i] == '=')
        i++;
    return s[i] == '[' ? i + 1 : 0;
}

static const char *scan_bracket(Cursor *c, const char *s, size_t width) {
    s += width;
    while (*s) {
        if (*s == ']') {
            size_t i = 1;
            while (s[i] == '=')
                i++;
            if (i + 1 == width && s[i] == ']')
                return s + width;
        }
        if (*s++ == '\n') {
            c->line++;
            c->line_start = s;
        }
    }
    error_at(c, "unterminated long bracket");
}

/* AUDIT[ORANGE] LUA-01 (source): locale strtod, 1..2 malformed, EOF line on long bracket */
static void lex(Cursor *c) {
    const char *s = c->next;
    for (;;) {
        while (isspace((unsigned char)*s)) {
            if (*s++ == '\n') {
                c->line++;
                c->line_start = s;
            }
        }
        if (s[0] != '-' || s[1] != '-')
            break;
        s += 2;
        size_t width = bracket_width(s);
        if (width)
            s = scan_bracket(c, s, width);
        else
            while (*s && *s != '\n')
                s++;
    }
    const char *start = s;
    c->col = (int)(s - c->line_start) + 1;
    c->tok = (unsigned char)*s;
    if (isalpha(c->tok) || *s == '_') {
        while (isalnum((unsigned char)*s) || *s == '_')
            s++;
        static const char *const keys[] = {"and",      "or",    "not",    "if",   "then",   "else",  "elseif",
                                           "end",      "while", "for",    "do",   "repeat", "until", "break",
                                           "function", "local", "return", "true", "false",  "nil",   "in"};
        c->tok = NAME;
        for (unsigned i = 0; i < sizeof(keys) / sizeof(*keys); i++)
            if (cf_str_eq(cf_str_between(start, s), cf_str_cstr(keys[i]))) {
                c->tok = AND + i;
                break;
            }
    } else if (isdigit(c->tok) || (*s == '.' && isdigit((unsigned char)s[1]))) {
        char *end;
        c->num = strtod(s, &end);
        s = end;
        if (isalpha((unsigned char)*s) || *s == '_' || *s == '.')
            error_at(c, "malformed number");
        c->tok = NUMBER;
    } else if (bracket_width(s)) {
        s = scan_bracket(c, s, bracket_width(s));
        c->tok = TEXT;
    } else if (*s == '"' || *s == '\'') {
        int quote = *s++;
        while (*s && *s != quote) {
            if (*s == '\n' || *s == '\r')
                error_at(c, "newline in string");
            if (*s == '\\' && s[1])
                s++;
            s++;
        }
        if (!*s)
            error_at(c, "unterminated string");
        s++;
        c->tok = TEXT;
    } else if (*s) {
        s++;
        if (*s == '=' && strchr("=~<>", *start)) {
            c->tok = *start == '=' ? EQ : *start == '~' ? NE : *start == '<' ? LE : GE;
            s++;
        } else if (*start == '.' && *s == '.') {
            c->tok = CONCAT;
            s++;
        }
    }
    c->text = cf_str_between(start, s);
    c->next = s;
}
