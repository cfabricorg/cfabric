/* miniperl: lexer and parser for the small Perl-5 bootstrap subset.
 *
 * The subset covers the parts of miniperl that build scripts rely on:
 *   $scalar / @array variables, numbers, double- and single-quoted strings,
 *   if / elsif / else, while, for, sub ... { }, return, my,
 *   arithmetical and comparison operators, print, and calls.
 *
 * Anything outside it is a diagnosed error, never a silent wrong answer. */
#include "miniperl.h"
#include "diag.h"

#include <stdarg.h>
#include <stdlib.h>
#include <ctype.h>

void mpl_die(int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cf_micro_diag_v_error_at(line, 0, fmt, ap);
    va_end(ap);
}

/* --- lexer ---------------------------------------------------------------- */

static bool mpl_kw(const char *s) {
    static const char *const kws[] = {
        "my", "our", "local", "sub", "return", "if", "elsif", "else",
        "unless", "while", "until", "for", "foreach", "next", "last",
        "print", "say", "exit", "die", "my", "print", "push", "pop"
    };
    for (size_t i = 0; i < sizeof(kws) / sizeof(*kws); i++)
        if (!strcmp(s, kws[i])) return true;
    return false;
}

static void mpl_lex_set(MplLex *lex, MplTokKind kind, int line) {
    memset(&lex->t, 0, sizeof(lex->t));
    lex->t.kind = kind;
    lex->t.line = line;
}

static int mpl_hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Read the next token. Comments run from '#' to end of line. */
static void mpl_next(MplLex *lex) {
    const char *s = lex->src;
    for (;;) {
        while (s[lex->pos] == ' ' || s[lex->pos] == '\t' ||
               s[lex->pos] == '\r' || s[lex->pos] == '\n') {
            if (s[lex->pos] == '\n') lex->line++;
            lex->pos++;
        }
        if (s[lex->pos] == '#') {
            while (s[lex->pos] && s[lex->pos] != '\n') lex->pos++;
            continue;
        }
        break;
    }
    int line = lex->line;
    char c = s[lex->pos];
    if (!c) { mpl_lex_set(lex, MPL_T_EOF, line); return; }

    /* Numbers: decimal, 0x hex, 0b binary, and 1_000 separators. */
    if (isdigit((unsigned char)c)) {
        size_t i = lex->pos;
        int base = 10;
        if (c == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) { base = 16; i += 2; }
        else if (c == '0' && (s[i + 1] == 'b' || s[i + 1] == 'B')) { base = 2; i += 2; }
        int64_t v = 0;
        bool any = false;
        while (s[i]) {
            if (s[i] == '_') { i++; continue; }
            int d = base == 16 ? mpl_hexval(s[i]) :
                    (s[i] >= '0' && s[i] <= '9' ? s[i] - '0' :
                     (s[i] >= 'a' && s[i] <= 'f' ? s[i] - 'a' + 10 : -1));
            if (d < 0 || d >= base) break;
            v = v * base + d;
            any = true;
            i++;
        }
        if (!any) mpl_die(line, "malformed number");
        if (s[i] == '.') mpl_die(line, "floating-point numbers are not supported yet");
        lex->pos = i;
        mpl_lex_set(lex, MPL_T_NUM, line);
        lex->t.num = v;
        return;
    }

    /* Variables: $name, @name, %name. */
    if (c == '$' || c == '@' || c == '%') {
        size_t i = lex->pos + 1;
        size_t n = 0;
        char name[256];
        name[n++] = c;
        while (isalnum((unsigned char)s[i]) || s[i] == '_') {
            if (n + 2 >= sizeof(name)) mpl_die(line, "variable name too long");
            name[n++] = s[i++];
        }
        if (n == 1) mpl_die(line, "expected a variable name after '%c'", c);
        name[n] = 0;
        lex->pos = i;
        mpl_lex_set(lex, MPL_T_ID, line);
        snprintf(lex->t.text, sizeof(lex->t.text), "%s", name);
        return;
    }

    /* Barewords: keywords and identifiers. */
    if (isalpha((unsigned char)c) || c == '_') {
        size_t i = lex->pos;
        size_t n = 0;
        char word[256];
        while (isalnum((unsigned char)s[i]) || s[i] == '_') {
            if (n + 2 >= sizeof(word)) mpl_die(line, "identifier too long");
            word[n++] = s[i++];
        }
        word[n] = 0;
        lex->pos = i;
        mpl_lex_set(lex, mpl_kw(word) ? MPL_T_KW : MPL_T_ID, line);
        snprintf(lex->t.text, sizeof(lex->t.text), "%s", word);
        return;
    }

    /* Strings: "..." with escapes, '...' literal. */
    if (c == '"' || c == '\'') {
        char quote = c;
        size_t i = lex->pos + 1;
        size_t n = 0;
        static char strbuf[MPL_MAX_STR];
        while (s[i] && s[i] != quote) {
            char ch = s[i++];
            if (quote == '"' && ch == '\\' && s[i]) {
                char e = s[i++];
                switch (e) {
                case 'n': ch = '\n'; break;
                case 't': ch = '\t'; break;
                case 'r': ch = '\r'; break;
                case '0': ch = '\0'; break;
                case '\\': ch = '\\'; break;
                case '"': ch = '"'; break;
                case '$': ch = '$'; break;
                case '@': ch = '@'; break;
                default: ch = e; break;
                }
            } else if (ch == '\n') {
                lex->line++;
            }
            if (n + 1 >= MPL_MAX_STR) mpl_die(line, "string literal too long");
            strbuf[n++] = ch;
        }
        if (s[i] != quote) mpl_die(line, "unterminated string");
        i++;
        lex->pos = i;
        mpl_lex_set(lex, MPL_T_STR, line);
        memcpy(lex->t.str, strbuf, n);
        lex->t.str[n] = 0;
        return;
    }

    /* Two-character operators. */
    static const char *const two[] = {
        "==", "!=", "<=", ">=", "&&", "||", "=~", "!~", "..", "**",
        "+=", "-=", "*=", "/=", ".=", "->", "//", "++", "--"
    };
    for (size_t i = 0; i < sizeof(two) / sizeof(*two); i++) {
        if (s[lex->pos] == two[i][0] && s[lex->pos + 1] == two[i][1]) {
            lex->pos += 2;
            mpl_lex_set(lex, MPL_T_SYM, line);
            snprintf(lex->t.text, sizeof(lex->t.text), "%s", two[i]);
            return;
        }
    }

    lex->pos++;
    mpl_lex_set(lex, MPL_T_SYM, line);
    lex->t.text[0] = c;
    lex->t.text[1] = 0;
}

void mpl_lex(MplLex *lex, const char *src) {
    memset(lex, 0, sizeof(*lex));
    lex->src = src;
    lex->line = 1;
    mpl_next(lex);
}

static bool mpl_is_sym(MplLex *lex, const char *sym) {
    return lex->t.kind == MPL_T_SYM && !strcmp(lex->t.text, sym);
}

static bool mpl_is_kw(MplLex *lex, const char *kw) {
    return lex->t.kind == MPL_T_KW && !strcmp(lex->t.text, kw);
}

static bool mpl_accept_sym(MplLex *lex, const char *sym) {
    if (!mpl_is_sym(lex, sym)) return false;
    mpl_next(lex);
    return true;
}


static void mpl_expect_sym(MplLex *lex, const char *sym) {
    if (!mpl_accept_sym(lex, sym))
        mpl_die(lex->t.line, "expected '%s', got '%s'", sym,
                lex->t.kind == MPL_T_EOF ? "end of file" : lex->t.text);
}

/* --- AST helpers ---------------------------------------------------------- */

static MplExpr *mpl_expr(MplExprKind kind, int line) {
    MplExpr *e = calloc(1, sizeof(*e));
    if (!e) mpl_die(line, "out of memory");
    e->kind = kind;
    e->line = line;
    return e;
}

static MplStmt *mpl_stmt(MplStmtKind kind, int line) {
    MplStmt *s = calloc(1, sizeof(*s));
    if (!s) mpl_die(line, "out of memory");
    s->kind = kind;
    s->line = line;
    return s;
}

static void mpl_push_stmt(MplStmt ***list, unsigned *n, MplStmt *s) {
    MplStmt **grown = realloc(*list, (*n + 1) * sizeof(**list));
    if (!grown) mpl_die(s->line, "out of memory");
    *list = grown;
    (*list)[(*n)++] = s;
}

/* --- parser --------------------------------------------------------------- */

static MplExpr *mpl_parse_expr(MplLex *lex);

/* An argument list is parsed by the caller; this collects comma-separated
 * expressions until the closing token. */
static void mpl_parse_args(MplLex *lex, MplExpr *call) {
    mpl_expect_sym(lex, "(");
    if (mpl_accept_sym(lex, ")")) return;
    for (;;) {
        MplExpr *a = mpl_parse_expr(lex);
        if (call->nargs >= MPL_MAX_ARGS)
            mpl_die(a->line, "too many arguments (limit %d)", MPL_MAX_ARGS);
        call->args = realloc(call->args, (call->nargs + 1) * sizeof(*call->args));
        if (!call->args) mpl_die(a->line, "out of memory");
        call->args[call->nargs++] = a;
        if (mpl_accept_sym(lex, ",")) continue;
        mpl_expect_sym(lex, ")");
        return;
    }
}

static MplExpr *mpl_parse_primary(MplLex *lex) {
    int line = lex->t.line;
    if (lex->t.kind == MPL_T_NUM) {
        MplExpr *e = mpl_expr(MPL_E_NUM, line);
        e->num = lex->t.num;
        mpl_next(lex);
        return e;
    }
    if (lex->t.kind == MPL_T_STR) {
        MplExpr *e = mpl_expr(MPL_E_STR, line);
        snprintf(e->str, sizeof(e->str), "%s", lex->t.str);
        mpl_next(lex);
        return e;
    }
    if (lex->t.kind == MPL_T_ID) {
        MplExpr *e = mpl_expr(MPL_E_VAR, line);
        snprintf(e->text, sizeof(e->text), "%s", lex->t.text);
        mpl_next(lex);
        /* A bareword followed by '(' is a function call. */
        if (mpl_is_sym(lex, "(")) {
            e->kind = MPL_E_CALL;
            mpl_parse_args(lex, e);
        }
        return e;
    }
    if (mpl_accept_sym(lex, "(")) {
        MplExpr *e = mpl_parse_expr(lex);
        mpl_expect_sym(lex, ")");
        return e;
    }
    /* List literal: (1, 2, 3) is already a call/paren; [] is a literal. */
    if (mpl_accept_sym(lex, "[")) {
        MplExpr *e = mpl_expr(MPL_E_LIST, line);
        if (mpl_accept_sym(lex, "]")) return e;
        for (;;) {
            MplExpr *item = mpl_parse_expr(lex);
            e->args = realloc(e->args, (e->nargs + 1) * sizeof(*e->args));
            if (!e->args) mpl_die(line, "out of memory");
            e->args[e->nargs++] = item;
            if (mpl_accept_sym(lex, ",")) continue;
            mpl_expect_sym(lex, "]");
            return e;
        }
    }
    if (mpl_is_kw(lex, "my") || mpl_is_kw(lex, "our") || mpl_is_kw(lex, "local")) {
        /* `my $x` and `my ($x, $y)` in an expression position. */
        mpl_next(lex);
        return mpl_parse_primary(lex);
    }
    /* A call with the parens omitted, e.g. `print $x`, `push @a, $v`. */
    if (lex->t.kind == MPL_T_KW && (!strcmp(lex->t.text, "print") ||
        !strcmp(lex->t.text, "say") || !strcmp(lex->t.text, "push") ||
        !strcmp(lex->t.text, "pop"))) {
        char name[256];
        snprintf(name, sizeof(name), "%s", lex->t.text);
        mpl_next(lex);
        MplExpr *e = mpl_expr(MPL_E_CALL, line);
        snprintf(e->text, sizeof(e->text), "%s", name);
        if (lex->t.kind != MPL_T_EOF && !mpl_is_sym(lex, ";") &&
            !mpl_is_sym(lex, "}") && !mpl_is_sym(lex, ")") &&
            !mpl_is_sym(lex, ",")) {
            for (;;) {
                MplExpr *a = mpl_parse_expr(lex);
                e->args = realloc(e->args, (e->nargs + 1) * sizeof(*e->args));
                if (!e->args) mpl_die(line, "out of memory");
                e->args[e->nargs++] = a;
                if (mpl_accept_sym(lex, ",")) continue;
                break;
            }
        }
        return e;
    }
    mpl_die(line, "unexpected '%s' in expression",
            lex->t.kind == MPL_T_EOF ? "end of file" : lex->t.text);
}

static MplExpr *mpl_parse_unary(MplLex *lex) {
    int line = lex->t.line;
    if (mpl_is_sym(lex, "-") || mpl_is_sym(lex, "!") || mpl_is_sym(lex, "+") ||
        mpl_is_sym(lex, "~")) {
        char op[8];
        snprintf(op, sizeof(op), "%s", lex->t.text);
        mpl_next(lex);
        MplExpr *e = mpl_expr(MPL_E_UNARY, line);
        snprintf(e->text, sizeof(e->text), "%s", op);
        e->a = mpl_parse_unary(lex);
        return e;
    }
    if (mpl_is_sym(lex, "++") || mpl_is_sym(lex, "--")) {
        char op[8];
        snprintf(op, sizeof(op), "%s", lex->t.text);
        mpl_next(lex);
        MplExpr *e = mpl_expr(MPL_E_INCDEC, line);
        snprintf(e->text, sizeof(e->text), "%s", op);
        e->a = mpl_parse_unary(lex);
        e->num = 0;   /* prefix */
        return e;
    }
    MplExpr *e = mpl_parse_primary(lex);
    if (mpl_is_sym(lex, "++") || mpl_is_sym(lex, "--")) {
        MplExpr *p = mpl_expr(MPL_E_INCDEC, lex->t.line);
        snprintf(p->text, sizeof(p->text), "%s", lex->t.text);
        mpl_next(lex);
        p->a = e;
        p->num = 1;   /* postfix */
        return p;
    }
    return e;
}

/* Precedence climbing for the binary operators the subset carries. */
static int mpl_binprec(const char *op) {
    if (!strcmp(op, "*") || !strcmp(op, "/") || !strcmp(op, "%") || !strcmp(op, "**")) return 7;
    if (!strcmp(op, "+") || !strcmp(op, "-") || !strcmp(op, ".")) return 6;
    if (!strcmp(op, "<") || !strcmp(op, ">") || !strcmp(op, "<=") || !strcmp(op, ">=")) return 5;
    if (!strcmp(op, "==") || !strcmp(op, "!=")) return 4;
    if (!strcmp(op, "&&")) return 3;
    if (!strcmp(op, "||")) return 2;
    return 0;
}

static MplExpr *mpl_parse_bin(MplLex *lex, int minprec) {
    MplExpr *left = mpl_parse_unary(lex);
    for (;;) {
        int prec = lex->t.kind == MPL_T_SYM ? mpl_binprec(lex->t.text) : 0;
        if (prec < minprec) return left;
        int line = lex->t.line;
        char op[8];
        snprintf(op, sizeof(op), "%s", lex->t.text);
        mpl_next(lex);
        MplExpr *right = mpl_parse_bin(lex, prec + 1);
        MplExpr *e = mpl_expr(MPL_E_OP, line);
        snprintf(e->text, sizeof(e->text), "%s", op);
        e->a = left;
        e->b = right;
        left = e;
    }
}

static MplExpr *mpl_parse_expr(MplLex *lex) {
    MplExpr *e = mpl_parse_bin(lex, 1);
    if (mpl_is_sym(lex, "?")) {
        int line = lex->t.line;
        mpl_next(lex);
        MplExpr *t = mpl_parse_expr(lex);
        mpl_expect_sym(lex, ":");
        MplExpr *f = mpl_parse_expr(lex);
        MplExpr *q = mpl_expr(MPL_E_TERNARY, line);
        q->a = e;
        q->b = t;
        q->c = f;
        return q;
    }
    /* Assignment, lowest precedence and right associative. */
    if (mpl_is_sym(lex, "=") || mpl_is_sym(lex, "+=") || mpl_is_sym(lex, "-=") ||
        mpl_is_sym(lex, "*=") || mpl_is_sym(lex, "/=") || mpl_is_sym(lex, ".=")) {
        int line = lex->t.line;
        char op[8];
        snprintf(op, sizeof(op), "%s", lex->t.text);
        mpl_next(lex);
        MplExpr *rhs = mpl_parse_expr(lex);
        MplExpr *a = mpl_expr(MPL_E_ASSIGN, line);
        snprintf(a->text, sizeof(a->text), "%s", op);
        a->a = e;
        a->b = rhs;
        return a;
    }
    return e;
}

static MplStmt *mpl_parse_block(MplLex *lex);

static char **mpl_var_list(MplLex *lex, unsigned *count, int *decl_my) {
    *count = 0;
    *decl_my = 0;
    if (mpl_is_kw(lex, "my") || mpl_is_kw(lex, "our") || mpl_is_kw(lex, "local")) {
        *decl_my = 1;
        mpl_next(lex);
    }
    char **names = NULL;
    bool paren = mpl_accept_sym(lex, "(");
    for (;;) {
        if (lex->t.kind != MPL_T_ID)
            mpl_die(lex->t.line, "expected a variable name");
        names = realloc(names, (*count + 1) * sizeof(*names));
        if (!names) mpl_die(lex->t.line, "out of memory");
        names[*count] = strdup(lex->t.text);
        if (!names[*count]) mpl_die(lex->t.line, "out of memory");
        (*count)++;
        mpl_next(lex);
        if (mpl_accept_sym(lex, ",")) continue;
        break;
    }
    if (paren) mpl_expect_sym(lex, ")");
    return names;
}

static MplStmt *mpl_parse_decl(MplLex *lex) {
    int line = lex->t.line;
    unsigned count = 0;
    int decl_my = 0;
    char **names = mpl_var_list(lex, &count, &decl_my);
    MplStmt *s = mpl_stmt(MPL_S_DECL, line);
    s->decl_my = decl_my;
    s->names = names;
    s->nnames = count;
    snprintf(s->text, sizeof(s->text), "%s", count ? names[0] : "");
    if (mpl_accept_sym(lex, "=")) s->e = mpl_parse_expr(lex);
    return s;
}

static void mpl_parse_stmt_into(MplLex *lex, MplStmt ***list, unsigned *n) {
    int line = lex->t.line;

    if (mpl_is_sym(lex, ";")) { mpl_next(lex); return; }

    if (mpl_is_kw(lex, "my") || mpl_is_kw(lex, "our") || mpl_is_kw(lex, "local")) {
        mpl_push_stmt(list, n, mpl_parse_decl(lex));
        mpl_accept_sym(lex, ";");
        return;
    }
    if (mpl_is_kw(lex, "if") || mpl_is_kw(lex, "unless")) {
        bool unless = mpl_is_kw(lex, "unless");
        mpl_next(lex);
        MplStmt *s = mpl_stmt(MPL_S_IF, line);
        mpl_expect_sym(lex, "(");
        s->e = mpl_parse_expr(lex);
        if (unless) {
            MplExpr *not = mpl_expr(MPL_E_UNARY, line);
            snprintf(not->text, sizeof(not->text), "!");
            not->a = s->e;
            s->e = not;
        }
        mpl_expect_sym(lex, ")");
        mpl_push_stmt(&s->body, &s->nbody, mpl_parse_block(lex));
        while (mpl_is_kw(lex, "elsif")) {
            int eline = lex->t.line;
            mpl_next(lex);
            MplStmt *elif = mpl_stmt(MPL_S_IF, eline);
            mpl_expect_sym(lex, "(");
            elif->e = mpl_parse_expr(lex);
            mpl_expect_sym(lex, ")");
            mpl_push_stmt(&elif->body, &elif->nbody, mpl_parse_block(lex));
            mpl_push_stmt(&s->els, &s->nels, elif);
        }
        if (mpl_is_kw(lex, "else")) {
            mpl_next(lex);
            mpl_push_stmt(&s->els, &s->nels, mpl_parse_block(lex));
        }
        mpl_push_stmt(list, n, s);
        return;
    }
    if (mpl_is_kw(lex, "while") || mpl_is_kw(lex, "until")) {
        bool until = mpl_is_kw(lex, "until");
        mpl_next(lex);
        MplStmt *s = mpl_stmt(MPL_S_WHILE, line);
        mpl_expect_sym(lex, "(");
        s->e = mpl_parse_expr(lex);
        if (until) {
            MplExpr *not = mpl_expr(MPL_E_UNARY, line);
            snprintf(not->text, sizeof(not->text), "!");
            not->a = s->e;
            s->e = not;
        }
        mpl_expect_sym(lex, ")");
        mpl_push_stmt(&s->body, &s->nbody, mpl_parse_block(lex));
        mpl_push_stmt(list, n, s);
        return;
    }
    if (mpl_is_kw(lex, "for") || mpl_is_kw(lex, "foreach")) {
        mpl_next(lex);
        MplStmt *s = mpl_stmt(MPL_S_FOR, line);
        if (mpl_is_kw(lex, "my") || mpl_is_kw(lex, "our") || mpl_is_kw(lex, "local") ||
            mpl_is_sym(lex, "(")) {
            unsigned count = 0;
            int decl_my = 0;
            char **names = mpl_var_list(lex, &count, &decl_my);
            if (count != 1) mpl_die(line, "foreach takes one loop variable");
            snprintf(s->text, sizeof(s->text), "%s", names[0]);
            free(names[0]);
            free(names);
        } else {
            if (lex->t.kind != MPL_T_ID)
                mpl_die(line, "expected a loop variable");
            snprintf(s->text, sizeof(s->text), "%s", lex->t.text);
            mpl_next(lex);
        }
        (void)mpl_accept_sym(lex, ",");
        /* `for my $x (@list)` leaves the list as the next parenthesized group. */
        /* `for my $x (@list)` leaves the list as the next parenthesized group. */
        mpl_expect_sym(lex, "(");
        s->e = mpl_parse_expr(lex);
        mpl_expect_sym(lex, ")");
        mpl_push_stmt(&s->body, &s->nbody, mpl_parse_block(lex));
        mpl_push_stmt(list, n, s);
        return;
    }
    if (mpl_is_kw(lex, "return")) {
        mpl_next(lex);
        MplStmt *s = mpl_stmt(MPL_S_RETURN, line);
        if (!mpl_is_sym(lex, ";") && !mpl_is_sym(lex, "}") && lex->t.kind != MPL_T_EOF)
            s->e = mpl_parse_expr(lex);
        mpl_accept_sym(lex, ";");
        mpl_push_stmt(list, n, s);
        return;
    }
    if (mpl_is_kw(lex, "next") || mpl_is_kw(lex, "last")) {
        char kw[16];
        snprintf(kw, sizeof(kw), "%s", lex->t.text);
        mpl_next(lex);
        MplStmt *s = mpl_stmt(MPL_S_LOOPCTRL, line);
        snprintf(s->text, sizeof(s->text), "%s", kw);
        mpl_accept_sym(lex, ";");
        mpl_push_stmt(list, n, s);
        return;
    }
    if (mpl_is_kw(lex, "exit") || mpl_is_kw(lex, "die")) {
        char kw[16];
        snprintf(kw, sizeof(kw), "%s", lex->t.text);
        mpl_next(lex);
        MplStmt *s = mpl_stmt(MPL_S_LOOPCTRL, line);
        snprintf(s->text, sizeof(s->text), "%s", kw);
        if (mpl_is_sym(lex, "(")) {
            mpl_next(lex);
            if (!mpl_accept_sym(lex, ")")) {
                s->e = mpl_parse_expr(lex);
                mpl_expect_sym(lex, ")");
            }
        } else if (!mpl_is_sym(lex, ";") && !mpl_is_sym(lex, "}") &&
                   lex->t.kind != MPL_T_EOF) {
            s->e = mpl_parse_expr(lex);
        }
        mpl_accept_sym(lex, ";");
        mpl_push_stmt(list, n, s);
        return;
    }
    if (mpl_is_kw(lex, "print") || mpl_is_kw(lex, "say")) {
        char kw[16];
        snprintf(kw, sizeof(kw), "%s", lex->t.text);
        mpl_next(lex);
        MplStmt *s = mpl_stmt(MPL_S_PRINT, line);
        snprintf(s->text, sizeof(s->text), "%s", kw);
        if (!mpl_is_sym(lex, ";") && !mpl_is_sym(lex, "}") && lex->t.kind != MPL_T_EOF)
            s->e = mpl_parse_expr(lex);
        mpl_accept_sym(lex, ";");
        mpl_push_stmt(list, n, s);
        return;
    }

    /* `push @a, v` / `pop @a` with the parens omitted. */
    if (mpl_is_kw(lex, "push") || mpl_is_kw(lex, "pop")) {
        char name[16];
        snprintf(name, sizeof(name), "%s", lex->t.text);
        mpl_next(lex);
        MplExpr *call = mpl_expr(MPL_E_CALL, line);
        snprintf(call->text, sizeof(call->text), "%s", name);
        if (mpl_is_sym(lex, "(")) {
            mpl_parse_args(lex, call);
        } else {
            for (;;) {
                MplExpr *a = mpl_parse_expr(lex);
                call->args = realloc(call->args, (call->nargs + 1) * sizeof(*call->args));
                if (!call->args) mpl_die(line, "out of memory");
                call->args[call->nargs++] = a;
                if (mpl_accept_sym(lex, ",")) continue;
                break;
            }
        }
        MplStmt *s = mpl_stmt(MPL_S_EXPR, line);
        s->e = call;
        mpl_accept_sym(lex, ";");
        mpl_push_stmt(list, n, s);
        return;
    }

    MplStmt *s = mpl_stmt(MPL_S_EXPR, line);
    s->e = mpl_parse_expr(lex);
    mpl_accept_sym(lex, ";");
    mpl_push_stmt(list, n, s);
}

static MplStmt *mpl_parse_block(MplLex *lex) {
    int line = lex->t.line;
    MplStmt *blk = mpl_stmt(MPL_S_BLOCK, line);
    mpl_expect_sym(lex, "{");
    while (!mpl_is_sym(lex, "}")) {
        if (lex->t.kind == MPL_T_EOF) mpl_die(line, "unterminated block");
        mpl_parse_stmt_into(lex, &blk->body, &blk->nbody);
    }
    mpl_next(lex);
    return blk;
}

/* A sub without a signature takes its arguments from @_. The first
 * `my ($a, $b) = @_;` (or `my $a = $_[0];`) at the start of the body names
 * them, so the parameter list is recovered from the body itself. */
static void mpl_infer_params(MplSub *sub) {
    for (unsigned i = 0; i < sub->nbody; i++) {
        MplStmt *s = sub->body[i];
        if (s->kind != MPL_S_DECL) break;
        if (s->e && s->e->kind == MPL_E_VAR && !strcmp(s->e->text, "@_")) {
            for (unsigned j = 0; j < s->nnames; j++) {
                MplExpr *p = mpl_expr(MPL_E_VAR, s->line);
                snprintf(p->text, sizeof(p->text), "%s", s->names[j]);
                sub->params = realloc(sub->params,
                    (sub->nparams + 1) * sizeof(*sub->params));
                if (!sub->params) mpl_die(s->line, "out of memory");
                sub->params[sub->nparams++] = p;
            }
        }
    }
}

static void mpl_parse_sub(MplLex *lex, MplProgram *out) {
    int line = lex->t.line;
    mpl_next(lex);   /* sub */
    if (lex->t.kind != MPL_T_ID) mpl_die(line, "expected a subroutine name");
    if (out->nsubs >= MPL_MAX_FUNCS)
        mpl_die(line, "too many subroutines (limit %d)", MPL_MAX_FUNCS);
    MplSub *sub = &out->subs[out->nsubs++];
    memset(sub, 0, sizeof(*sub));
    snprintf(sub->name, sizeof(sub->name), "%s", lex->t.text);
    sub->line = line;
    mpl_next(lex);
    if (mpl_is_sym(lex, "(")) {
        mpl_next(lex);
        if (!mpl_accept_sym(lex, ")")) {
            for (;;) {
                if (lex->t.kind != MPL_T_ID)
                    mpl_die(lex->t.line, "expected a parameter variable");
                MplExpr *p = mpl_expr(MPL_E_VAR, lex->t.line);
                snprintf(p->text, sizeof(p->text), "%s", lex->t.text);
                sub->params = realloc(sub->params, (sub->nparams + 1) * sizeof(*sub->params));
                if (!sub->params) mpl_die(lex->t.line, "out of memory");
                sub->params[sub->nparams++] = p;
                mpl_next(lex);
                if (mpl_accept_sym(lex, ",")) continue;
                mpl_expect_sym(lex, ")");
                break;
            }
        }
    }
    MplStmt *blk = mpl_parse_block(lex);
    sub->body = blk->body;
    sub->nbody = blk->nbody;
    free(blk);
    if (sub->nparams == 0) mpl_infer_params(sub);
}

void mpl_parse(const char *source, const char *path, MplProgram *out) {
    MplLex lex;
    memset(out, 0, sizeof(*out));
    out->path = path;
    out->src = source;
    mpl_lex(&lex, source);
    while (lex.t.kind != MPL_T_EOF) {
        if (mpl_is_kw(&lex, "sub")) {
            mpl_parse_sub(&lex, out);
            continue;
        }
        mpl_parse_stmt_into(&lex, &out->top, &out->ntop);
    }
}
