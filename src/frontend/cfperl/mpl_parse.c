/* cfperl: lexer and parser for the small Perl-5 bootstrap subset.
 *
 * The subset covers the parts of cfperl that build scripts rely on:
 *   $scalar / @array variables, numbers, double- and single-quoted strings,
 *   if / elsif / else, while, for, sub ... { }, return, my,
 *   arithmetical and comparison operators, print, and calls.
 *
 * Anything outside it is a diagnosed error, never a silent wrong answer. */
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#include "cfperl.h"
#include "cf_str.h"
#include "diag.h"
#include "module_path.h"
#include "policy.h"

#include <stdarg.h>
#include <stdlib.h>
#include <ctype.h>
#include <sys/stat.h>

void mpl_die(int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cf_micro_diag_v_error_at(line, 0, fmt, ap);
    va_end(ap);
}

/* Nodes, decoded literals and list storage share one compilation lifetime.
 * A new parse also releases blocks left by a diagnostic's longjmp. */
typedef struct MplBlock {
    struct MplBlock *prev;
    size_t used, size;
    uint64_t data[];
} MplBlock;

static MplBlock *blocks;

void mpl_release(void) {
    while (blocks) {
        MplBlock *prev = blocks->prev;
        free(blocks);
        blocks = prev;
    }
}

void *mpl_alloc(size_t bytes) {
    if (bytes > SIZE_MAX - sizeof(MplBlock) - 7) mpl_die(0, "allocation too large");
    bytes = (bytes + 7) & ~(size_t)7;
    if (!blocks || bytes > blocks->size - blocks->used) {
        size_t size = bytes < 16384 ? 16384 : bytes;
        MplBlock *b = calloc(1, sizeof(*b) + size);
        if (!b) mpl_die(0, "out of memory");
        b->prev = blocks;
        b->size = size;
        blocks = b;
    }
    void *result = (char *)blocks->data + blocks->used;
    blocks->used += bytes;
    return result;
}

/* Grow at powers of two. Old arrays stay valid until lowering finishes. */
static void *mpl_grow(void *list, unsigned count, size_t width) {
    if (count & (count - 1)) return list;
    if (count > SIZE_MAX / width / 2) mpl_die(0, "list too large");
    void *next = mpl_alloc((count ? 2 * (size_t)count : 1) * width);
    if (count) memcpy(next, list, count * width);
    return next;
}

/* --- lexer ---------------------------------------------------------------- */

static bool mpl_kw(CfStr s) {
    switch (s.len) {
    case 2: return MPL_IS(s, "my") || MPL_IS(s, "if");
    case 3: return MPL_IS(s, "our") || MPL_IS(s, "sub") || MPL_IS(s, "for") ||
                   MPL_IS(s, "say") || MPL_IS(s, "die") || MPL_IS(s, "pop");
    case 4: return MPL_IS(s, "open") || MPL_IS(s, "else") || MPL_IS(s, "next") || MPL_IS(s, "last") ||
                   MPL_IS(s, "exit") || MPL_IS(s, "push");
    case 5: return MPL_IS(s, "close") || MPL_IS(s, "local") || MPL_IS(s, "elsif") || MPL_IS(s, "while") ||
                   MPL_IS(s, "until") || MPL_IS(s, "print");
    case 6: return MPL_IS(s, "return") || MPL_IS(s, "unless");
    case 7: return MPL_IS(s, "foreach") || MPL_IS(s, "opendir") || MPL_IS(s, "readdir");
    case 8: return MPL_IS(s, "closedir");
    default: return false;
    }
}

static int mpl_hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static CfStr mpl_unescape(CfStr raw, bool single) {
    char *buf = mpl_alloc(raw.len);
    size_t n = 0;
    for (size_t i = 0; i < raw.len; i++) {
        char c = raw.ptr[i];
        if (c == '\\') {
            c = raw.ptr[++i]; /* scanner already consumed the escaped byte */
            if (single) {
                if (c != '\'' && c != '\\') buf[n++] = '\\';
            } else switch (c) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case '0': c = '\0'; break;
            }
        }
        buf[n++] = c;
    }
    return cf_str(buf, n);
}

static bool mpl_pair(char a, char b) {
    switch (a) {
    case '+': case '-': case '*': case '/': case '.':
        return b == '=' || a == b || (a == '-' && b == '>');
    case '=': case '!': return b == '=' || b == '~' || (a == '=' && b == '>');
    case '<': case '>': return b == '=';
    case '&': case '|': return a == b;
    default: return false;
    }
}

/* Perl skips POD paragraphs, so a native block can carry declarations
 * that Perl cannot parse. An __END__ marker can hide a portable fallback
 * from this frontend. Only recognize directives at the start of a line. */
static CfStr mpl_source_line(const char *p, const char *end) {
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    const char *stop = nl ? nl : end;
    while (stop > p && isspace((unsigned char)stop[-1])) stop--;
    return cf_str_between(p, stop);
}

static const char *mpl_skip_line(MplLex *lex, const char *p) {
    const char *nl = memchr(p, '\n', (size_t)(lex->end - p));
    if (!nl) return lex->end;
    lex->line++;
    return nl + 1;
}

static void mpl_next(MplLex *lex) {
    const char *p = lex->next, *end = lex->end;
    lex->parallel = (CfStr){0};
    while (p < end) {
        bool bol = p == lex->start || p[-1] == '\n';
        if (bol && *p == '=' && end - p > 1 && isalpha((unsigned char)p[1])) {
            CfStr line = mpl_source_line(p, end);
            p = mpl_skip_line(lex, p);
            if (MPL_IS(line, "=begin cfabric") || MPL_IS(line, "=cut")) continue;
            while (p < end && !MPL_IS(mpl_source_line(p, end), "=cut"))
                p = mpl_skip_line(lex, p);
            if (p < end) p = mpl_skip_line(lex, p);
        } else if (bol && *p == '_' && (MPL_IS(mpl_source_line(p, end), "__END__") ||
                                        MPL_IS(mpl_source_line(p, end), "__DATA__"))) {
            p = end;
        } else if (*p == '#') {
            /* An optional hint for the next open. Stock Perl runs the
             * same loop serially. Only accept a single scalar name. */
            CfStr hint = CF_STR_LIT("# cfperl: parallel ");
            if ((size_t)(end-p) > hint.len && !memcmp(p, hint.ptr, hint.len)) {
                CfStr name = mpl_source_line(p + hint.len, end);
                if (name.len < 2 || name.len >= CF_IDENT_SIZE || name.ptr[0] != '$')
                    mpl_die(lex->line, "expected a parallel worker limit variable");
                for (size_t i = 1; i < name.len; i++)
                    if (!isalnum((unsigned char)name.ptr[i]) && name.ptr[i] != '_')
                        mpl_die(lex->line, "invalid parallel worker limit variable");
                lex->parallel = name;
            }
            p = mpl_skip_line(lex, p);
        } else if (isspace((unsigned char)*p)) {
            lex->line += *p++ == '\n';
        } else break;
    }
    int line = lex->line;
    MplTok *t = &lex->t;
    t->line = line;
    if (p == end) {
        t->kind = MPL_T_EOF;
        t->text = CF_STR_LIT("end of file");
        lex->next = p;
        return;
    }
    const char *start = p;
    char c = *p;
    if (isdigit((unsigned char)c)) {
        int base = 10;
        if (c == '0' && end - p >= 2) {
            if (p[1] == 'x' || p[1] == 'X') base = 16;
            if (p[1] == 'b' || p[1] == 'B') base = 2;
            if (base != 10) p += 2;
        }
        uint64_t v = 0;
        bool any = false;
        while (p < end) {
            if (*p == '_') { p++; continue; }
            int d = mpl_hexval(*p);
            if (d < 0 || d >= base) break;
            /* AUDIT[ORANGE] PERL-18 (source): uint64 overflow wraps; 010 parsed decimal; no 1e5/bare blocks */
            v = v * base + d;
            any = true;
            p++;
        }
        if (!any) mpl_die(line, "malformed number");
        t->kind = MPL_T_NUM;
        if (base == 10 && end - p >= 2 && *p == '.' && isdigit((unsigned char)p[1])) {
            p++;
            while (p < end && isdigit((unsigned char)*p)) p++;
            lex->dynamic = true;
            t->kind = MPL_T_REAL;
        }
        t->num = (int64_t)v;
    } else if (c == '"' || c == '\'' || c == '`') {
        start = ++p;
        bool escaped = false;
        t->interpolate = false;
        while (p < end && *p != c) {
            if (c != '\'' && *p == '$') t->interpolate = true;
            if (*p == '\\') {
                escaped = true;
                if (++p == end) break;
            }
            lex->line += *p++ == '\n';
        }
        if (p == end) mpl_die(line, "unterminated string");
        t->kind = c == '`' ? MPL_T_SHELL : MPL_T_STR;
        t->text = cf_str_between(start, p);
        if (escaped && !t->interpolate) t->text = mpl_unescape(t->text, c == '\'');
        lex->next = p + 1;
        return;
    } else if (c == '$' || c == '@' || isalpha((unsigned char)c) || c == '_' ||
               (c == '%' && end - p >= 2 && (isalpha((unsigned char)p[1]) || p[1] == '_'))) {
        if (c == '$' && end - p > 1 && p[1] == '?') {
            t->kind = MPL_T_ID;
            t->text = CF_STR_LIT("$?");
            lex->next = p + 2;
            lex->dynamic = true;
            return;
        }
        if (c == '%') lex->dynamic = true;
        bool sigil = c == '$' || c == '@' || c == '%';
        p++;
        for (;;) {
            while (p < end && (isalnum((unsigned char)*p) || *p == '_')) p++;
            if (sigil || end - p < 3 || p[0] != ':' || p[1] != ':' ||
                (!isalpha((unsigned char)p[2]) && p[2] != '_')) break;
            p += 2;
        }
        if (sigil && p == start + 1) mpl_die(line, "expected a variable name after '%c'", c);
        if (p - start >= CF_IDENT_SIZE) mpl_die(line, "identifier too long");
        CfStr word = cf_str_between(start, p);
        t->kind = !sigil && mpl_kw(word) && !mpl_external(lex->externs, word) ? MPL_T_KW : MPL_T_ID;
    } else {
        p++;
        if (p < end && mpl_pair(c, *p)) p++;
        t->kind = MPL_T_SYM;
    }
    t->text = cf_str_between(start, p);
    lex->next = p;
}

#define mpl_is_sym(lex, sym) ((lex)->t.kind == MPL_T_SYM && MPL_IS((lex)->t.text, sym))
#define mpl_is_kw(lex, kw) ((lex)->t.kind == MPL_T_KW && MPL_IS((lex)->t.text, kw))

#define mpl_accept_sym(lex, sym) mpl_accept(lex, CF_STR_LIT(sym))
static bool mpl_accept(MplLex *lex, CfStr sym) {
    if (lex->t.kind != MPL_T_SYM || !cf_str_eq(lex->t.text, sym)) return false;
    mpl_next(lex);
    return true;
}

#define mpl_expect_sym(lex, sym) mpl_expect(lex, CF_STR_LIT(sym))
static void mpl_expect(MplLex *lex, CfStr sym) {
    if (!mpl_accept(lex, sym))
        mpl_die(lex->t.line, "expected '%.*s', got '%.*s'", CF_STR_FMT(sym),
                CF_STR_FMT(lex->t.text));
}

/* --- AST helpers ---------------------------------------------------------- */

static MplExpr *mpl_expr(MplExprKind kind, int line) {
    MplExpr *e = mpl_alloc(sizeof(*e));
    e->kind = kind;
    e->line = line;
    return e;
}

static MplStmt *mpl_stmt(MplStmtKind kind, int line) {
    MplStmt *s = mpl_alloc(sizeof(*s));
    s->kind = kind;
    s->line = line;
    return s;
}

static void mpl_push_stmt(MplStmt ***list, unsigned *n, MplStmt *s) {
    *list = mpl_grow(*list, *n, sizeof(**list));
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
        call->args = mpl_grow(call->args, call->nargs, sizeof(*call->args));
        call->args[call->nargs++] = a;
        if (mpl_accept_sym(lex, "=>")) {
            if (a->kind == MPL_E_VAR && !strchr("$@%", a->text.ptr[0])) a->kind = MPL_E_STR;
            continue;
        }
        if (mpl_accept_sym(lex, ",")) {
            if (mpl_accept_sym(lex, ")")) return;
            continue;
        }
        mpl_expect_sym(lex, ")");
        return;
    }
}

static MplExpr *mpl_string_part(MplExpr *lhs, MplExpr *rhs, int line) {
    if (!lhs) return rhs;
    MplExpr *cat = mpl_expr(MPL_E_OP, line);
    cat->text = CF_STR_LIT(".");
    cat->a = lhs;
    cat->b = rhs;
    return cat;
}

static MplExpr *mpl_literal(CfStr text, int line) {
    MplExpr *s = mpl_expr(MPL_E_STR, line);
    s->text = memchr(text.ptr, '\\', text.len) ? mpl_unescape(text, false) : text;
    return s;
}

/* Split before decoding escapes, so \$ stays literal. These substitutions
 * accept names and named fields, never arbitrary expressions. */
/* AUDIT[RED] PERL-16 (source): interpolation skips $a[0], $h{k}, @a; "$a[0]" yields $a."[0]" */
static MplExpr *mpl_string_expr(MplLex *lex) {
    MplTok t = lex->t;
    if (!t.interpolate) {
        MplExpr *s = mpl_expr(MPL_E_STR, t.line);
        s->text = t.text;
        return s;
    }
    const char *part = t.text.ptr, *p = part, *end = p + t.text.len;
    MplExpr *result = NULL;
    while (p < end) {
        if (*p == '\\') { p += 2; continue; }
        if (*p++ != '$') continue;
        const char *dollar = p - 1;
        bool braced = p < end && *p == '{';
        if (braced) p++;
        const char *name = p;
        while (p < end && (isalnum((unsigned char)*p) || *p == '_')) p++;
        if (p == name) continue;
        if (p - name + 1 >= CF_IDENT_SIZE) mpl_die(t.line, "identifier too long");
        MplExpr *var = mpl_expr(MPL_E_VAR, t.line);
        if (braced) {
            if (p == end || *p != '}') mpl_die(t.line, "unterminated scalar interpolation");
            char *id = mpl_alloc(1 + (size_t)(p - name));
            id[0] = '$';
            memcpy(id + 1, name, (size_t)(p - name));
            var->text = cf_str(id, 1 + (size_t)(p - name));
            p++;
        } else var->text = cf_str_between(dollar, p);
        if (!braced && CF_STR_PREFIX_LIT(p, (size_t)(end - p), "->{")) {
            p += 3;
            const char *key = p;
            while (p < end && (isalnum((unsigned char)*p) || *p == '_')) p++;
            if (p == key || p == end || *p != '}') mpl_die(t.line, "expected a named field in string");
            MplExpr *field = mpl_expr(MPL_E_FIELD, t.line);
            field->a = var;
            field->text = cf_str_between(key, p);
            if (!lex->externs || lex->objects) {
                lex->dynamic = lex->objects = true;
                field->b = mpl_literal(field->text, t.line);
            }
            var = field;
            p++;
        }
        if (part != dollar)
            result = mpl_string_part(result, mpl_literal(cf_str_between(part, dollar), t.line), t.line);
        result = mpl_string_part(result, var, t.line);
        part = p;
    }
    if (part != end || !result || result->kind != MPL_E_OP)
        result = mpl_string_part(result, mpl_literal(cf_str_between(part, end), t.line), t.line);
    return result;
}

/* Read qw directly from the source. Its words are literal, even when they
 * look like variables, operators or comments to the ordinary lexer. */
static MplExpr *mpl_qw(MplLex *lex) {
    int line = lex->t.line;
    const char *p = lex->next;
    while (p < lex->end && isspace((unsigned char)*p)) lex->line += *p++ == '\n';
    if (p == lex->end || !ispunct((unsigned char)*p) || *p == '\\')
        mpl_die(line, "expected a delimiter after qw");
    char open = *p++, close = open;
    const char *pairs = "([{<";
    const char *pair = strchr(pairs, open);
    if (pair) close = ")]}>"[pair - pairs];
    MplExpr *list = mpl_expr(MPL_E_LIST, line);
    unsigned depth = 1;
    while (p < lex->end) {
        if (*p == close && depth == 1) {
            lex->next = p + 1;
            mpl_next(lex);
            return list;
        }
        if (isspace((unsigned char)*p)) {
            lex->line += *p++ == '\n';
            continue;
        }
        MplExpr *word = mpl_expr(MPL_E_STR, lex->line);
        const char *start = p;
        bool escaped = false;
        while (p < lex->end && !isspace((unsigned char)*p)) {
            if (*p == close) {
                if (depth == 1) break;
                depth--;
            } else if (*p == open) depth++;
            else if (*p == '\\' && p + 1 < lex->end &&
                     (p[1] == open || p[1] == close || p[1] == '\\')) {
                escaped = true;
                p++;
            }
            p++;
        }
        word->text = cf_str_between(start, p);
        if (escaped) {
            char *buf = mpl_alloc(word->text.len);
            size_t n = 0;
            for (const char *q = start; q < p; q++) {
                if (*q == '\\' && q + 1 < p && (q[1] == open || q[1] == close || q[1] == '\\')) q++;
                buf[n++] = *q;
            }
            word->text = cf_str(buf, n);
        }
        list->args = mpl_grow(list->args, list->nargs, sizeof(*list->args));
        list->args[list->nargs++] = word;
    }
    mpl_die(line, "unterminated qw list");
}

static MplExpr *mpl_parse_primary(MplLex *lex) {
    int line = lex->t.line;
    if (mpl_accept_sym(lex, "{")) {
        lex->dynamic = lex->objects = true;
        MplExpr *h = mpl_expr(MPL_E_HASHREF, line);
        while (!mpl_accept_sym(lex, "}")) {
            MplExpr *key = mpl_parse_expr(lex);
            if (mpl_accept_sym(lex, "=>")) {
                if (key->kind == MPL_E_VAR && !strchr("$@%", key->text.ptr[0])) key->kind = MPL_E_STR;
            } else mpl_expect_sym(lex, ",");
            h->args = mpl_grow(h->args, h->nargs, sizeof(*h->args));
            h->args[h->nargs++] = key;
            h->args = mpl_grow(h->args, h->nargs, sizeof(*h->args));
            h->args[h->nargs++] = mpl_parse_expr(lex);
            if (mpl_accept_sym(lex, "}")) break;
            mpl_expect_sym(lex, ",");
        }
        return h;
    }
    if (mpl_is_kw(lex, "readdir")) {
        mpl_next(lex);
        bool paren = mpl_accept_sym(lex, "(");
        if (lex->t.kind != MPL_T_ID) mpl_die(line, "expected a directory handle");
        MplExpr *e = mpl_expr(MPL_E_READDIR, line);
        e->text = lex->t.text;
        mpl_next(lex);
        if (paren) mpl_expect_sym(lex, ")");
        return e;
    }
    if (mpl_is_sym(lex, "/") || mpl_is_sym(lex, "/=") || mpl_is_sym(lex, "//")) {
        const char *start = lex->t.text.ptr + 1, *end = start;
        bool special = false;
        while (end < lex->end && *end != '/') {
            if (*end == '\n') mpl_die(line, "newline in regex");
            if (strchr("\\.^$*+?()[]{}|", *end)) special = true;
            if (*end == '\\' && ++end == lex->end) break;
            end++;
        }
        if (end == lex->end) mpl_die(line, "unterminated match");
        if (start == end) mpl_die(line, "empty regex reuse is unsupported");
        MplExpr *e = mpl_expr(MPL_E_MATCH, line);
        e->text = cf_str_between(start, end);
        if (e->text.len > 1 && start[0] == '$' && (isalpha((unsigned char)start[1]) || start[1] == '_')) {
            for (const char *q = start + 2; q < end; q++)
                if (!isalnum((unsigned char)*q) && *q != '_') mpl_die(line, "expected a single pattern variable");
            e->b = mpl_expr(MPL_E_VAR, line);
            e->b->text = e->text;
        }
        lex->next = end + 1;
        if (lex->next < lex->end && *lex->next == 'i') {
            e->num |= MPL_RE_FOLD;
            lex->next++;
        }
        if (lex->next < lex->end && isalpha((unsigned char)*lex->next))
            mpl_die(line, "unsupported regex flag");
        if (special || e->num) {
            lex->dynamic = true;
            e->num |= MPL_RE_DFA;
        }
        mpl_next(lex);
        return e;
    }
    if (mpl_accept_sym(lex, "<")) {
        MplExpr *e = mpl_expr(MPL_E_READ, line);
        if (lex->t.kind != MPL_T_ID) mpl_die(line, "expected a filehandle after '<'");
        e->text = lex->t.text;
        mpl_next(lex);
        mpl_expect_sym(lex, ">");
        return e;
    }
    if (lex->t.kind == MPL_T_SHELL) {
        lex->dynamic = true;
        MplExpr *e = mpl_expr(MPL_E_CALL, line);
        e->text = CF_STR_LIT("qx");
        e->nargs = 1;
        e->args = mpl_alloc(sizeof(*e->args));
        e->args[0] = mpl_string_expr(lex);
        mpl_next(lex);
        return e;
    }
    if (lex->t.kind == MPL_T_REAL) {
        MplExpr *e = mpl_expr(MPL_E_REAL, line);
        e->text = lex->t.text;
        mpl_next(lex);
        return e;
    }
    if (lex->t.kind == MPL_T_NUM) {
        MplExpr *e = mpl_expr(MPL_E_NUM, line);
        e->num = lex->t.num;
        mpl_next(lex);
        return e;
    }
    if (lex->t.kind == MPL_T_STR) {
        MplExpr *e = mpl_string_expr(lex);
        mpl_next(lex);
        return e;
    }
    if (lex->t.kind == MPL_T_ID && MPL_IS(lex->t.text, "qw")) {
        lex->dynamic = true;
        return mpl_qw(lex);
    }
    if (lex->t.kind == MPL_T_ID) {
        MplExpr *e = mpl_expr(MPL_E_VAR, line);
        e->text = lex->t.text;
        mpl_next(lex);
        if (MPL_IS(e->text, "__PACKAGE__")) {
            e->kind = MPL_E_STR;
            e->text = lex->package;
        } else if (MPL_IS(e->text, "bless") && !mpl_external(lex->externs, e->text)) {
            lex->dynamic = lex->objects = true;
            e->kind = MPL_E_CALL;
            if (mpl_is_sym(lex, "(")) mpl_parse_args(lex, e);
            else {
                e->args = mpl_alloc(2 * sizeof(*e->args));
                e->args[e->nargs++] = mpl_parse_expr(lex);
                if (mpl_accept_sym(lex, ",")) e->args[e->nargs++] = mpl_parse_expr(lex);
            }
            if (e->nargs == 1) {
                e->args = mpl_grow(e->args, 1, sizeof(*e->args));
                e->args[1] = mpl_expr(MPL_E_STR, line);
                e->args[1]->text = lex->package;
                e->nargs++;
            }
            if (e->nargs != 2) mpl_die(line, "bless expects a reference and optional class name");
        } else if (e->text.ptr[0] == '$' && (mpl_is_sym(lex, "[") || mpl_is_sym(lex, "{"))) {
            bool hash = mpl_is_sym(lex, "{");
            lex->dynamic = true;
            mpl_next(lex);
            e->kind = MPL_E_INDEX;
            e->num = hash;
            e->a = mpl_parse_expr(lex);
            if (hash && e->a->kind == MPL_E_VAR && !strchr("$@%", e->a->text.ptr[0]))
                e->a->kind = MPL_E_STR;
            if (hash) mpl_expect_sym(lex, "}");
            else mpl_expect_sym(lex, "]");
        } else if (mpl_is_sym(lex, "(")) {
            e->kind = mpl_external(lex->externs, e->text) ? MPL_E_EXTERN : MPL_E_CALL;
            if (e->kind == MPL_E_CALL &&
                (MPL_IS(e->text, "cf_match_span") ||
                 MPL_IS(e->text, "substr") || MPL_IS(e->text, "index") || MPL_IS(e->text, "read") || MPL_IS(e->text, "unpack")))
                lex->dynamic = true;
            mpl_parse_args(lex, e);
        } else if (MPL_IS(e->text, "shift") && (mpl_is_sym(lex, ";") || mpl_is_sym(lex, "}") ||
                   mpl_is_sym(lex, ")") || mpl_is_sym(lex, ","))) {
            lex->dynamic = true;
            e->kind = MPL_E_CALL;
        } else if (MPL_IS(e->text, "ref") || MPL_IS(e->text, "system") || MPL_IS(e->text, "keys") || MPL_IS(e->text, "values") ||
                   MPL_IS(e->text, "exists") || MPL_IS(e->text, "delete") ||
                   MPL_IS(e->text, "defined") || MPL_IS(e->text, "scalar") ||
                   MPL_IS(e->text, "length") || MPL_IS(e->text, "chomp") ||
                   MPL_IS(e->text, "shift") || MPL_IS(e->text, "sort") || MPL_IS(e->text, "unshift")) {
            e->kind = MPL_E_CALL;
            e->args = mpl_alloc(sizeof(*e->args));
            if (MPL_IS(e->text, "chomp") && mpl_is_sym(lex, ";")) {
                e->args[0] = mpl_expr(MPL_E_VAR, line);
                e->args[0]->text = CF_STR_LIT("$_");
            } else e->args[0] = mpl_parse_primary(lex);
            e->nargs = 1;
            if (MPL_IS(e->text, "unshift")) {
                while (mpl_accept_sym(lex, ",")) {
                    e->args = mpl_grow(e->args, e->nargs, sizeof(*e->args));
                    e->args[e->nargs++] = mpl_parse_expr(lex);
                }
            }
        }
        if (mpl_external(lex->externs, e->text)) return e;
        if (MPL_IS(e->text, "undef") || MPL_IS(e->text, "@ARGV") ||
            (e->kind == MPL_E_CALL && (MPL_IS(e->text, "join") || MPL_IS(e->text, "system") || MPL_IS(e->text, "qx") || MPL_IS(e->text, "exists") ||
             MPL_IS(e->text, "delete") || MPL_IS(e->text, "keys") || MPL_IS(e->text, "values") ||
             MPL_IS(e->text, "defined") || MPL_IS(e->text, "ref") || MPL_IS(e->text, "chomp") || MPL_IS(e->text, "sort") ||
             MPL_IS(e->text, "shift") || MPL_IS(e->text, "unshift")))) lex->dynamic = true;
        return e;
    }
    /* AUDIT[BLACK] PERL-06 (verified): [10,20,30] parsed as MPL_E_LIST -> evaluates to scalar 3 */
    if (mpl_is_sym(lex, "(") || mpl_is_sym(lex, "[")) {
        bool square = mpl_is_sym(lex, "[");
        mpl_next(lex);
        MplExpr *list = NULL;
        if (!(square ? mpl_is_sym(lex, "]") : mpl_is_sym(lex, ")"))) {
            MplExpr *first = mpl_parse_expr(lex);
            if (!square && mpl_accept_sym(lex, ")")) return first;
            list = mpl_expr(MPL_E_LIST, line);
            for (;;) {
                if (mpl_accept_sym(lex, "=>")) {
                    if (first->kind == MPL_E_VAR && !strchr("$@%", first->text.ptr[0]))
                        first->kind = MPL_E_STR;
                } else if (!(square ? mpl_is_sym(lex, "]") : mpl_is_sym(lex, ")"))) {
                    mpl_expect_sym(lex, ",");
                }
                list->args = mpl_grow(list->args, list->nargs, sizeof(*list->args));
                list->args[list->nargs++] = first;
                if (square ? mpl_is_sym(lex, "]") : mpl_is_sym(lex, ")")) break;
                first = mpl_parse_expr(lex);
            }
        }
        if (square) mpl_expect_sym(lex, "]");
        else mpl_expect_sym(lex, ")");
        lex->dynamic = true;
        return list ? list : mpl_expr(MPL_E_LIST, line);
    }
    if (mpl_is_kw(lex, "my") || mpl_is_kw(lex, "our") || mpl_is_kw(lex, "local")) {
        /* Preserve the lexical declaration in while (my $line = ...). */
        mpl_next(lex);
        MplExpr *var = mpl_parse_primary(lex);
        if (var->kind != MPL_E_VAR) mpl_die(line, "expected a variable");
        var->num = 1;
        return var;
    }
    /* A call with the parens omitted, e.g. `print $x`, `push @a, $v`. */
    if (lex->t.kind == MPL_T_KW && (MPL_IS(lex->t.text, "print") ||
        MPL_IS(lex->t.text, "say") || MPL_IS(lex->t.text, "push") ||
        MPL_IS(lex->t.text, "pop"))) {
        CfStr name = lex->t.text;
        mpl_next(lex);
        MplExpr *e = mpl_expr(MPL_E_CALL, line);
        e->text = name;
        if (mpl_is_sym(lex, "(")) {
            mpl_parse_args(lex, e);
            return e;
        }
        if (lex->t.kind != MPL_T_EOF && !mpl_is_sym(lex, ";") &&
            !mpl_is_sym(lex, "}") && !mpl_is_sym(lex, ")") &&
            !mpl_is_sym(lex, ",")) {
            for (;;) {
                MplExpr *a = mpl_parse_expr(lex);
                e->args = mpl_grow(e->args, e->nargs, sizeof(*e->args));
                e->args[e->nargs++] = a;
                if (MPL_IS(name, "pop")) break;
                if (mpl_accept_sym(lex, ",")) continue;
                break;
            }
        }
        return e;
    }
    mpl_die(line, "unexpected '%.*s' in expression",
            CF_STR_FMT(lex->t.text));
}

static MplExpr *mpl_parse_unary(MplLex *lex) {
    int line = lex->t.line;
    if (mpl_is_sym(lex, "-") && lex->end - lex->next >= 2 &&
        strchr("dflBsp", lex->next[0]) && isspace((unsigned char)lex->next[1])) {
        MplExpr *e = mpl_expr(MPL_E_UNARY, line);
        e->text = cf_str(lex->t.text.ptr, 2);
        lex->next++;
        mpl_next(lex);
        e->a = mpl_parse_unary(lex);
        lex->dynamic = true;
        return e;
    }
    if (mpl_is_sym(lex, "-") || mpl_is_sym(lex, "!") || mpl_is_sym(lex, "+") ||
        mpl_is_sym(lex, "~")) {
        CfStr op = lex->t.text;
        mpl_next(lex);
        MplExpr *e = mpl_expr(MPL_E_UNARY, line);
        e->text = op;
        e->a = mpl_parse_unary(lex);
        return e;
    }
    if (mpl_is_sym(lex, "++") || mpl_is_sym(lex, "--")) {
        CfStr op = lex->t.text;
        mpl_next(lex);
        MplExpr *e = mpl_expr(MPL_E_INCDEC, line);
        e->text = op;
        e->a = mpl_parse_unary(lex);
        lex->needs_numeric = true;
        e->num = 0;   /* prefix */
        return e;
    }
    MplExpr *e = mpl_parse_primary(lex);
    while (mpl_accept_sym(lex, "->")) {
        bool braces = mpl_accept_sym(lex, "{");
        MplExpr *field = mpl_expr(MPL_E_FIELD, line);
        field->a = e;
        if (braces && (!lex->externs || lex->objects)) {
            lex->dynamic = lex->objects = true;
            field->b = mpl_parse_expr(lex);
            if (field->b->kind == MPL_E_VAR && !strchr("$@%", field->b->text.ptr[0]))
                field->b->kind = MPL_E_STR;
        } else {
            if (lex->t.kind != MPL_T_ID && lex->t.kind != MPL_T_KW)
                mpl_die(line, "expected field or method name after '->'");
            field->text = lex->t.text;
            mpl_next(lex);
            if (!braces && (lex->objects || mpl_is_sym(lex, "("))) {
                lex->dynamic = lex->objects = true;
                field->kind = MPL_E_METHOD;
                if (e->kind == MPL_E_VAR && !strchr("$@%", e->text.ptr[0])) e->kind = MPL_E_STR;
                if (mpl_is_sym(lex, "(")) mpl_parse_args(lex, field);
            }
        }
        if (braces) mpl_expect_sym(lex, "}");
        e = field;
    }
    if (mpl_is_sym(lex, "++") || mpl_is_sym(lex, "--")) {
        MplExpr *p = mpl_expr(MPL_E_INCDEC, lex->t.line);
        p->text = lex->t.text;
        mpl_next(lex);
        p->a = e;
        lex->needs_numeric = true;
        p->num = 1;   /* postfix */
        return p;
    }
    return e;
}

/* Precedence climbing for the binary operators the subset carries. */
static int mpl_binprec(CfStr op) {
    if (MPL_IS(op, "=~") || MPL_IS(op, "!~")) return 8;
    if (MPL_IS(op, "*") || MPL_IS(op, "/") || MPL_IS(op, "%") || MPL_IS(op, "**")) return 7;
    if (MPL_IS(op, "+") || MPL_IS(op, "-") || MPL_IS(op, ".")) return 6;
    if (MPL_IS(op, "<") || MPL_IS(op, ">") || MPL_IS(op, "<=") || MPL_IS(op, ">=")) return 5;
    if (MPL_IS(op, "==") || MPL_IS(op, "!=")) return 4;
    if (MPL_IS(op, "&&")) return 3;
    if (MPL_IS(op, "||")) return 2;
    return 0;
}

static MplExpr *mpl_parse_bin(MplLex *lex, int minprec) {
    MplExpr *left = mpl_parse_unary(lex);
    for (;;) {
        int prec = lex->t.kind == MPL_T_SYM ? mpl_binprec(lex->t.text) : 0;
        if (lex->t.kind == MPL_T_ID && (MPL_IS(lex->t.text, "eq") || MPL_IS(lex->t.text, "ne"))) {
            lex->dynamic = true;
            prec = 4;
        }
        if (prec < minprec) return left;
        int line = lex->t.line;
        CfStr op = lex->t.text;
        mpl_next(lex);
        if (prec == 8) {
            if (lex->t.kind != MPL_T_SYM || lex->t.text.ptr[0] != '/')
                mpl_die(line, "expected /pattern/ after match operator");
            MplExpr *match = mpl_parse_primary(lex);
            match->a = left;
            if (MPL_IS(op, "!~")) match->num |= MPL_RE_NEGATE;
            left = match;
            lex->dynamic = true;
            continue;
        }
        MplExpr *right = mpl_parse_bin(lex, prec + 1);
        if (!MPL_IS(op, ".")) {
            lex->needs_numeric = true;
            if (left->kind == MPL_E_STR || right->kind == MPL_E_STR) lex->dynamic = true;
        }
        MplExpr *e = mpl_expr(MPL_E_OP, line);
        e->text = op;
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
        if (t->kind == MPL_E_STR || f->kind == MPL_E_STR) lex->dynamic = true;
        return q;
    }
    /* Assignment, lowest precedence and right associative. */
    if (mpl_is_sym(lex, "=") || mpl_is_sym(lex, "+=") || mpl_is_sym(lex, "-=") ||
        mpl_is_sym(lex, "*=") || mpl_is_sym(lex, "/=") || mpl_is_sym(lex, ".=")) {
        int line = lex->t.line;
        CfStr op = lex->t.text;
        mpl_next(lex);
        MplExpr *rhs = mpl_parse_expr(lex);
        MplExpr *a = mpl_expr(MPL_E_ASSIGN, line);
        a->text = op;
        a->a = e;
        a->b = rhs;
        if (!MPL_IS(op, ".=")) lex->needs_numeric = true;
        if (rhs->kind == MPL_E_STR || (rhs->kind == MPL_E_OP && MPL_IS(rhs->text, ".")))
            lex->dynamic = true;
        return a;
    }
    return e;
}

static MplStmt *mpl_parse_block(MplLex *lex);

/* AUDIT[RED] PERL-11 (source): my/our/local collapse to decl_my=1; local never binds/restores */
static CfStr *mpl_var_list(MplLex *lex, unsigned *count, int *decl_my) {
    *count = 0;
    *decl_my = 0;
    if (mpl_is_kw(lex, "my") || mpl_is_kw(lex, "our") || mpl_is_kw(lex, "local")) {
        *decl_my = 1;
        mpl_next(lex);
    }
    CfStr *names = NULL;
    bool paren = mpl_accept_sym(lex, "(");
    for (;;) {
        if (lex->t.kind != MPL_T_ID)
            mpl_die(lex->t.line, "expected a variable name");
        names = mpl_grow(names, *count, sizeof(*names));
        names[*count] = lex->t.text;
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
    CfStr *names = mpl_var_list(lex, &count, &decl_my);
    MplStmt *s = mpl_stmt(MPL_S_DECL, line);
    s->decl_my = decl_my;
    s->names = names;
    s->nnames = count;
    s->text = names[0];
    if (mpl_accept_sym(lex, "=")) {
        s->e = mpl_parse_expr(lex);
        if (s->e->kind == MPL_E_STR || (s->e->kind == MPL_E_OP && MPL_IS(s->e->text, ".")))
            lex->stored_text = true;
        if (s->text.ptr[0] == '@' && !(s->e->kind == MPL_E_VAR && MPL_IS(s->e->text, "@_")))
            lex->dynamic = true;
    }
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
            not->text = CF_STR_LIT("!");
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
            not->text = CF_STR_LIT("!");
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
        if (mpl_is_sym(lex, "(")) {
            s->text = CF_STR_LIT("$_");
        } else if (mpl_is_kw(lex, "my") || mpl_is_kw(lex, "our") || mpl_is_kw(lex, "local")) {
            unsigned count = 0;
            int decl_my = 0;
            CfStr *names = mpl_var_list(lex, &count, &decl_my);
            if (count != 1) mpl_die(line, "foreach takes one loop variable");
            s->text = names[0];
        } else {
            if (lex->t.kind != MPL_T_ID)
                mpl_die(line, "expected a loop variable");
            s->text = lex->t.text;
            mpl_next(lex);
        }
        (void)mpl_accept_sym(lex, ",");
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
        CfStr kw = lex->t.text;
        mpl_next(lex);
        MplStmt *s = mpl_stmt(MPL_S_LOOPCTRL, line);
        s->text = kw;
        mpl_accept_sym(lex, ";");
        mpl_push_stmt(list, n, s);
        return;
    }
    if (mpl_is_kw(lex, "exit") || mpl_is_kw(lex, "die")) {
        CfStr kw = lex->t.text;
        mpl_next(lex);
        MplStmt *s = mpl_stmt(MPL_S_LOOPCTRL, line);
        s->text = kw;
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
    if (mpl_is_kw(lex, "open") || mpl_is_kw(lex, "close") ||
        mpl_is_kw(lex, "opendir") || mpl_is_kw(lex, "closedir")) {
        bool dir = mpl_is_kw(lex, "opendir") || mpl_is_kw(lex, "closedir");
        bool open = mpl_is_kw(lex, "open") || mpl_is_kw(lex, "opendir");
        MplStmtKind kind = dir ? (open ? MPL_S_OPENDIR : MPL_S_CLOSEDIR)
                               : (open ? MPL_S_OPEN : MPL_S_CLOSE);
        MplStmt *s = mpl_stmt(kind, line);
        if (kind == MPL_S_OPEN) s->parallel = lex->parallel;
        mpl_next(lex);
        bool paren = mpl_accept_sym(lex, "(");
        if (open && mpl_is_kw(lex, "my")) mpl_next(lex);
        if (lex->t.kind != MPL_T_ID) mpl_die(line, "expected a filehandle");
        s->handle = lex->t.text;
        mpl_next(lex);
        if (open) {
            mpl_expect_sym(lex, ",");
            if (!dir) {
                if (lex->t.kind != MPL_T_STR) mpl_die(line, "expected a literal open mode");
                s->text = lex->t.text;
                mpl_next(lex);
                mpl_expect_sym(lex, ",");
            }
            s->e = mpl_parse_expr(lex);
        }
        if (paren) mpl_expect_sym(lex, ")");
        if (lex->t.kind == MPL_T_ID && MPL_IS(lex->t.text, "or")) {
            mpl_next(lex);
            if (!mpl_is_kw(lex, "die")) mpl_die(line, "expected 'die' after 'or'");
            mpl_next(lex);
            if (!mpl_is_sym(lex, ";") && !mpl_is_sym(lex, "}") && lex->t.kind != MPL_T_EOF)
                s->error = mpl_parse_expr(lex);
        }
        mpl_accept_sym(lex, ";");
        mpl_push_stmt(list, n, s);
        return;
    }
    if (mpl_is_kw(lex, "print") || mpl_is_kw(lex, "say")) {
        CfStr kw = lex->t.text, handle = {0};
        mpl_next(lex);
        if (mpl_accept_sym(lex, "{")) {
            if (lex->t.kind != MPL_T_ID) mpl_die(line, "expected a filehandle");
            handle = lex->t.text;
            mpl_next(lex);
            mpl_expect_sym(lex, "}");
        } else if (lex->t.kind == MPL_T_ID) {
            MplLex look = *lex;
            mpl_next(&look);
            bool builtin = MPL_IS(lex->t.text, "scalar") || MPL_IS(lex->t.text, "length") ||
                MPL_IS(lex->t.text, "keys") || MPL_IS(lex->t.text, "values") ||
                MPL_IS(lex->t.text, "defined") || MPL_IS(lex->t.text, "exists") ||
                MPL_IS(lex->t.text, "delete") || MPL_IS(lex->t.text, "sort") ||
                MPL_IS(lex->t.text, "shift") || MPL_IS(lex->t.text, "ref") || MPL_IS(lex->t.text, "system");
            if (MPL_IS(lex->t.text, "STDERR") || MPL_IS(lex->t.text, "STDOUT") ||
                (!builtin && (look.t.kind == MPL_T_STR || look.t.kind == MPL_T_NUM ||
                 (look.t.kind == MPL_T_ID && !MPL_IS(look.t.text, "eq") && !MPL_IS(look.t.text, "ne"))))) {
                handle = lex->t.text;
                *lex = look;
            }
        }
        unsigned first = *n;
        for (;;) {
            MplStmt *s = mpl_stmt(MPL_S_PRINT, line);
            s->handle = handle;
            if (!mpl_is_sym(lex, ";") && !mpl_is_sym(lex, "}") && lex->t.kind != MPL_T_EOF)
                s->e = mpl_parse_expr(lex);
            mpl_push_stmt(list, n, s);
            bool more = mpl_accept_sym(lex, ",");
            s->text = more ? CF_STR_LIT("print") : kw;
            if (!more) break;
        }
        if (mpl_is_kw(lex, "if") || mpl_is_kw(lex, "unless")) {
            bool invert = mpl_is_kw(lex, "unless");
            mpl_next(lex);
            MplStmt *guard = mpl_stmt(MPL_S_IF, line);
            guard->e = mpl_parse_expr(lex);
            if (invert) {
                MplExpr *neg = mpl_expr(MPL_E_UNARY, line);
                neg->text = CF_STR_LIT("!");
                neg->a = guard->e;
                guard->e = neg;
            }
            guard->nbody = *n - first;
            guard->body = mpl_alloc(guard->nbody * sizeof(*guard->body));
            memcpy(guard->body, *list + first, guard->nbody * sizeof(*guard->body));
            (*list)[first] = guard;
            *n = first + 1;
        }
        mpl_accept_sym(lex, ";");
        return;
    }

    /* `push @a, v` / `pop @a` with the parens omitted. */
    if (mpl_is_kw(lex, "push") || mpl_is_kw(lex, "pop")) {
        CfStr name = lex->t.text;
        mpl_next(lex);
        MplExpr *call = mpl_expr(MPL_E_CALL, line);
        call->text = name;
        if (mpl_is_sym(lex, "(")) {
            mpl_parse_args(lex, call);
        } else {
            for (;;) {
                MplExpr *a = mpl_parse_expr(lex);
                call->args = mpl_grow(call->args, call->nargs, sizeof(*call->args));
                call->args[call->nargs++] = a;
                if (mpl_accept_sym(lex, ",")) continue;
                break;
            }
        }
        if (call->nargs > 2 || (call->nargs == 2 && (call->args[1]->kind == MPL_E_STR ||
            call->args[1]->kind == MPL_E_READ || call->args[1]->kind == MPL_E_READDIR ||
            (call->args[1]->kind == MPL_E_OP && MPL_IS(call->args[1]->text, ".")))))
            lex->dynamic = true;
        if (call->nargs == 2 && call->args[1]->kind == MPL_E_VAR) lex->needs_numeric = true;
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
        if (s->e && s->e->kind == MPL_E_VAR && MPL_IS(s->e->text, "@_")) {
            for (unsigned j = 0; j < s->nnames; j++) {
                CfStr p = s->names[j];
                if (sub->nparams == MPL_MAX_ARGS) mpl_die(s->line, "too many parameters");
                sub->params = mpl_grow(sub->params, sub->nparams, sizeof(*sub->params));
                sub->params[sub->nparams++] = p;
            }
        }
    }
}

static void mpl_parse_sub(MplLex *lex, MplProgram *out) {
    int line = lex->t.line;
    mpl_next(lex);   /* sub */
    if (lex->t.kind != MPL_T_ID && !(lex->objects && lex->t.kind == MPL_T_KW))
        mpl_die(line, "expected a subroutine name");
    if (out->nsubs >= MPL_MAX_FUNCS)
        mpl_die(line, "too many subroutines (limit %d)", MPL_MAX_FUNCS);
    MplSub *sub = &out->subs[out->nsubs++];
    sub->name = lex->t.text;
    sub->package = lex->package;
    sub->line = line;
    mpl_next(lex);
    if (mpl_is_sym(lex, "(")) {
        mpl_next(lex);
        if (!mpl_accept_sym(lex, ")")) {
            for (;;) {
                if (lex->t.kind != MPL_T_ID)
                    mpl_die(lex->t.line, "expected a parameter variable");
                CfStr p = lex->t.text;
                if (sub->nparams == MPL_MAX_ARGS) mpl_die(line, "too many parameters");
                sub->params = mpl_grow(sub->params, sub->nparams, sizeof(*sub->params));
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
    if (sub->nparams == 0) {
        sub->inferred = true;
        mpl_infer_params(sub);
    }
}

static unsigned mpl_record_id(MplLex *lex, CfStr name) {
    for (unsigned i = 0; i < lex->nrecords; i++)
        if (cf_str_eq(name, cf_str_cstr(lex->records[i].name))) return i;
    return UINT32_MAX;
}

static CType mpl_parse_type(MplLex *lex, bool result) {
    CfStr name = lex->t.text;
    CType type = {0};
    if (lex->t.kind != MPL_T_ID) mpl_die(lex->t.line, "expected extern type");
    if (MPL_IS(name, "str")) type = (CType){.base = TY_I8, .ptr_depth = 1};
    else if (MPL_IS(name, "ptr")) type.ptr_depth = 1;
    else if (MPL_IS(name, "void") && result) type.base = TY_VOID;
    else if (MPL_IS(name, "i8")) type.base = TY_I8;
    else if (MPL_IS(name, "u8")) type.base = TY_U8;
    else if (MPL_IS(name, "i16")) type.base = TY_I16;
    else if (MPL_IS(name, "u16")) type.base = TY_U16;
    else if (MPL_IS(name, "i32")) type.base = TY_I32;
    else if (MPL_IS(name, "u32")) type.base = TY_U32;
    else if (MPL_IS(name, "i64")) type.base = TY_I64;
    else if (MPL_IS(name, "u64")) type.base = TY_U64;
    else mpl_die(lex->t.line, "invalid extern type '%.*s'", CF_STR_FMT(name));
    if (MPL_IS(name, "ptr")) {
        mpl_next(lex);
        if (mpl_accept_sym(lex, "<")) {
            unsigned id = mpl_record_id(lex, lex->t.text);
            if (id == UINT32_MAX) mpl_die(lex->t.line, "unknown extern struct '%.*s'", CF_STR_FMT(lex->t.text));
            type.base = TY_STRUCT_BASE + id;
            mpl_next(lex);
            mpl_expect_sym(lex, ">");
        }
        return type;
    }
    if (cf_type_size(type) > cf_ptr_size())
        mpl_die(lex->t.line, "extern type '%.*s' exceeds target word size", CF_STR_FMT(name));
    mpl_next(lex);
    return type;
}

static void mpl_parse_record(MplLex *lex) {
    mpl_next(lex);
    if (lex->t.kind != MPL_T_ID || lex->nrecords == MAX_STRUCTS)
        mpl_die(lex->t.line, "expected extern struct name");
    if (mpl_record_id(lex, lex->t.text) != UINT32_MAX)
        mpl_die(lex->t.line, "duplicate extern struct '%.*s'", CF_STR_FMT(lex->t.text));
    lex->records = mpl_grow(lex->records, lex->nrecords, sizeof(*lex->records));
    StructDef *record = &lex->records[lex->nrecords++];
    cf_str_terminate(record->name, lex->t.text);
    record->align = 1;
    mpl_next(lex);
    mpl_expect_sym(lex, "{");
    while (!mpl_accept_sym(lex, "}")) {
        int line = lex->t.line;
        if ((lex->t.kind != MPL_T_ID && lex->t.kind != MPL_T_KW) || record->num_fields == UINT16_MAX)
            mpl_die(line, "expected extern field name");
        CfStr name = lex->t.text;
        for (unsigned i = 0; i < record->num_fields; i++)
            if (cf_str_eq(record->fields[i].name, name)) mpl_die(line, "duplicate field '%.*s'", CF_STR_FMT(name));
        mpl_next(lex);
        mpl_expect_sym(lex, ":");
        CType t = mpl_parse_type(lex, false);
        if (mpl_accept_sym(lex, "[")) {
            if (t.base != TY_I8 || !t.ptr_depth || lex->t.kind != MPL_T_NUM ||
                lex->t.num <= 0 || lex->t.num > INT32_MAX)
                mpl_die(line, "inline strings require str[positive length]");
            t.is_array = 1;
            t.array_len = (uint32_t)lex->t.num;
            mpl_next(lex);
            mpl_expect_sym(lex, "]");
        }
        uint32_t align = t.is_array ? 1 : cf_type_align(t);
        uint32_t offset = (record->size + align - 1) & ~(align - 1);
        uint32_t bytes = t.is_array ? t.array_len : cf_type_size(t);
        if (offset > INT32_MAX || bytes > INT32_MAX - offset) mpl_die(line, "extern struct too large");
        record->fields = mpl_grow(record->fields, record->num_fields, sizeof(*record->fields));
        record->fields[record->num_fields++] = (StructField){.name = name, .type = t, .offset = offset};
        if (align > record->align) record->align = align;
        record->size = offset + bytes;
        if (!mpl_accept_sym(lex, ",")) mpl_expect_sym(lex, ";");
    }
    record->size = (record->size + record->align - 1) & ~(record->align - 1);
    mpl_accept_sym(lex, ";");
}

static void mpl_parse_extern(MplLex *lex) {
    MplExtern *fn = mpl_alloc(sizeof(*fn));
    fn->line = lex->t.line;
    mpl_next(lex);
    if (lex->t.kind == MPL_T_ID && MPL_IS(lex->t.text, "struct")) {
        mpl_parse_record(lex);
        return;
    }
    if (!mpl_is_kw(lex, "sub")) mpl_die(fn->line, "expected 'sub' after extern");
    mpl_next(lex);
    if ((lex->t.kind != MPL_T_ID && lex->t.kind != MPL_T_KW) ||
        strchr("$@%", lex->t.text.ptr[0])) mpl_die(fn->line, "expected extern symbol");
    fn->name = lex->t.text;
    if (mpl_external(lex->externs, fn->name))
        mpl_die(fn->line, "duplicate extern '%.*s'", CF_STR_FMT(fn->name));
    fn->next = lex->externs;
    lex->externs = fn;
    mpl_next(lex);
    mpl_expect_sym(lex, "(");
    if (!mpl_accept_sym(lex, ")")) {
        do {
            if (fn->arity == MPL_MAX_ARGS) mpl_die(fn->line, "too many extern parameters");
            if (lex->t.kind != MPL_T_ID || lex->t.text.ptr[0] != '$')
                mpl_die(lex->t.line, "expected scalar extern parameter");
            mpl_next(lex);
            mpl_expect_sym(lex, ":");
            fn->params = mpl_grow(fn->params, fn->arity, sizeof(*fn->params));
            fn->params[fn->arity++] = mpl_parse_type(lex, false);
        } while (mpl_accept_sym(lex, ","));
        mpl_expect_sym(lex, ")");
    }
    mpl_expect_sym(lex, "->");
    fn->result = mpl_parse_type(lex, true);
    mpl_expect_sym(lex, ";");
}

/* Keep each unit's statements separate until all use/require sites are
 * known. A later use can run before a textually earlier require. */
typedef struct MplModule MplModule;
typedef struct {
    MplModule *target;
    unsigned at;
    bool early;
} MplLoad;

struct MplModule {
    const char *path;
    CfStr name;
    MplStmt **top;
    MplLoad *loads;
    unsigned ntop, nloads;
    bool loading, emitted;
};

typedef struct MplLib {
    struct MplLib *next;
    char dir[];
} MplLib;

typedef struct MplExports {
    struct MplExports *next;
    CfStr package;
    MplExpr *defaults, *optional;
    bool enabled;
} MplExports;

typedef struct {
    MplModule *files[MPL_MAX_FUNCS];
    unsigned count;
    MplLib *libs;
    MplExports *exports;
    bool find_bin;
} MplModules;

/* Only accept literal arguments to compile-time directives. In particular,
 * do not evaluate an expression or interpolate a path to find source files. */
static MplExpr *mpl_literals(MplLex *lex) {
    bool paren = mpl_accept_sym(lex, "(");
    MplExpr *list = mpl_expr(MPL_E_LIST, lex->t.line);
    while (!(paren ? mpl_is_sym(lex, ")") : mpl_is_sym(lex, ";"))) {
        if (lex->t.kind == MPL_T_ID && MPL_IS(lex->t.text, "qw")) {
            MplExpr *words = mpl_qw(lex);
            for (unsigned i = 0; i < words->nargs; i++) {
                list->args = mpl_grow(list->args, list->nargs, sizeof(*list->args));
                list->args[list->nargs++] = words->args[i];
            }
        } else {
            if (lex->t.kind != MPL_T_STR || lex->t.interpolate ||
                (lex->next[-1] == '"' && memchr(lex->t.text.ptr, '@', lex->t.text.len)))
                mpl_die(lex->t.line, "expected a literal string or qw list");
            MplExpr *word = mpl_expr(MPL_E_STR, lex->t.line);
            word->text = lex->t.text;
            list->args = mpl_grow(list->args, list->nargs, sizeof(*list->args));
            list->args[list->nargs++] = word;
            mpl_next(lex);
        }
        if (!mpl_accept_sym(lex, ",")) break;
    }
    if (paren) mpl_expect_sym(lex, ")");
    mpl_expect_sym(lex, ";");
    return list;
}

static void mpl_prepend_lib(MplModules *modules, CfStr dir) {
    MplLib *lib = mpl_alloc(sizeof(*lib) + dir.len + 2);
    memcpy(lib->dir, dir.ptr, dir.len);
    lib->dir[dir.len] = '/'; /* cf_module_path_join takes an importer path */
    lib->next = modules->libs;
    modules->libs = lib;
}

static void mpl_use_lib(MplLex *lex, MplModules *modules) {
    mpl_next(lex);
    /* Resolve FindBin against the entry script, including in nested
     * modules. Only a literal suffix is allowed, never arbitrary Perl. */
    const char prefix[] = "$FindBin::Bin";
    size_t n = sizeof(prefix)-1;
    CfStr arg = lex->t.text;
    if (modules->find_bin && lex->t.kind == MPL_T_STR && lex->t.interpolate &&
        arg.len >= n && !memcmp(arg.ptr, prefix, n) && (arg.len == n || arg.ptr[n] == '/')) {
        for (size_t i = n; i < arg.len; i++)
            if (!arg.ptr[i] || strchr("$@\\", arg.ptr[i]))
                mpl_die(lex->t.line, "expected literal FindBin path suffix");
        const char *entry = modules->files[0]->path;
        const char *slash = strrchr(entry, '/');
        size_t base = slash ? (size_t)(slash-entry) : 1;
        char *dir = mpl_alloc(base + arg.len - n + 1);
        memcpy(dir, slash ? entry : ".", base);
        memcpy(dir+base, arg.ptr+n, arg.len-n);
        mpl_prepend_lib(modules, cf_str(dir, base + arg.len - n));
        mpl_next(lex);
        mpl_expect_sym(lex, ";");
        return;
    }
    MplExpr *dirs = mpl_literals(lex);
    if (!dirs->nargs) mpl_die(dirs->line, "use lib expects a directory");
    /* Each directive prepends its directories, preserving list order. */
    for (unsigned i = dirs->nargs; i; i--) {
        CfStr dir = dirs->args[i-1]->text;
        if (!dir.len || memchr(dir.ptr, 0, dir.len)) mpl_die(dirs->line, "invalid library path");
        mpl_prepend_lib(modules, dir);
    }
}

/* Import bindings are compiler metadata. Both spellings call the same
 * generated function, including when a worker is started by name. */
static unsigned mpl_import_id(const MplProgram *p, CfStr package, CfStr name) {
    for (unsigned i = 0; i < p->nimports; i++) {
        const MplImport *alias = &p->imports[i];
        if (cf_str_eq(package, alias->package) && cf_str_eq(name, p->subs[alias->sub].name))
            return alias->sub;
    }
    return p->nsubs;
}

unsigned mpl_sub_id(const MplProgram *p, CfStr package, CfStr name) {
    for (unsigned i = 0; i < p->nsubs; i++)
        if (cf_str_eq(package, p->subs[i].package) && cf_str_eq(name, p->subs[i].name))
            return i;
    return mpl_import_id(p, package, name);
}

static MplExports *mpl_exports(MplModules *modules, CfStr package) {
    for (MplExports *e = modules->exports; e; e = e->next)
        if (cf_str_eq(package, e->package)) return e;
    MplExports *e = mpl_alloc(sizeof(*e));
    e->package = package;
    e->next = modules->exports;
    modules->exports = e;
    return e;
}

static CfStr mpl_export_name(MplExpr *word) {
    CfStr name = word->text;
    if (name.len && name.ptr[0] == '&') name = cf_str(name.ptr + 1, name.len - 1);
    if (!name.len || isdigit((unsigned char)name.ptr[0]))
        mpl_die(word->line, "expected an exported subroutine name");
    for (size_t i = 0; i < name.len; i++)
        if (!isalnum((unsigned char)name.ptr[i]) && name.ptr[i] != '_')
            mpl_die(word->line, "only simple subroutine exports are supported");
    return name;
}

static bool mpl_export_decl(MplLex *lex, MplModules *modules) {
    MplLex look = *lex;
    bool our = mpl_is_kw(&look, "our");
    if (our) mpl_next(&look);
    if (look.t.kind != MPL_T_ID ||
        (!MPL_IS(look.t.text, "@EXPORT") && !MPL_IS(look.t.text, "@EXPORT_OK"))) return false;
    MplExports *exports = mpl_exports(modules, lex->package);
    bool optional = MPL_IS(look.t.text, "@EXPORT_OK");
    *lex = look;
    mpl_next(lex);
    if (our && mpl_accept_sym(lex, ";")) return true;
    mpl_expect_sym(lex, "=");
    MplExpr *names = mpl_literals(lex);
    for (unsigned i = 0; i < names->nargs; i++)
        names->args[i]->text = mpl_export_name(names->args[i]);
    if (optional) exports->optional = names;
    else exports->defaults = names;
    return true;
}

static bool mpl_exports_name(MplExpr *list, CfStr name) {
    for (unsigned i = 0; list && i < list->nargs; i++)
        if (cf_str_eq(name, list->args[i]->text)) return true;
    return false;
}

static void mpl_import(MplProgram *out, MplModules *modules, CfStr caller,
                       MplTok module, MplExpr *requested) {
    if (requested && !requested->nargs) return; /* use Foo (); */
    if (mpl_sub_id(out, module.text, CF_STR_LIT("import")) < out->nsubs)
        mpl_die(module.line, "custom import methods are unsupported");
    MplExports *exports = mpl_exports(modules, module.text);
    if (!exports->enabled) {
        if (requested) mpl_die(module.line, "'%.*s' does not use Exporter", CF_STR_FMT(module.text));
        return;
    }
    MplExpr *names = requested ? requested : exports->defaults;
    for (unsigned i = 0; names && i < names->nargs; i++) {
        CfStr name = mpl_export_name(names->args[i]);
        if (requested && !mpl_exports_name(exports->defaults, name) &&
            !mpl_exports_name(exports->optional, name))
            mpl_die(module.line, "'%.*s' is not exported by '%.*s'", CF_STR_FMT(name), CF_STR_FMT(module.text));
        unsigned id = mpl_sub_id(out, module.text, name);
        if (id == out->nsubs)
            mpl_die(module.line, "undefined export '%.*s::%.*s'", CF_STR_FMT(module.text), CF_STR_FMT(name));
        unsigned previous = mpl_sub_id(out, caller, name);
        if (previous == id) continue;
        if (previous != out->nsubs)
            mpl_die(module.line, "conflicting import '%.*s' in '%.*s'", CF_STR_FMT(name), CF_STR_FMT(caller));
        out->imports = mpl_grow(out->imports, out->nimports, sizeof(*out->imports));
        out->imports[out->nimports++] = (MplImport){caller, id};
    }
}

static char *mpl_module_path(MplModules *modules, unsigned unit, bool named, const char *file, int line) {
    char *path = NULL;
    for (MplLib *lib = named ? modules->libs : NULL; lib; lib = lib->next) {
        path = cf_module_path_join(lib->dir, file);
        if (!path) mpl_die(line, "cannot resolve module path");
        cf_safe_check_read(path, "CFPerl module", line);
        struct stat st;
        if (!stat(path, &st) && S_ISREG(st.st_mode)) break;
        free(path);
        path = NULL;
    }
    if (!path) path = cf_module_resolve(modules->files[named ? 0 : unit]->path, file);
    if (!path) mpl_die(line, "cannot resolve module path");
    cf_safe_check_read(path, "CFPerl module", line);
    /* A named import and a quoted path can refer to the same module. */
    char *canonical = realpath(path, NULL);
    const char *resolved = canonical ? canonical : path;
    char *key = mpl_alloc(strlen(resolved) + 1);
    strcpy(key, resolved);
    free(canonical);
    free(path);
    return key;
}

static void mpl_parse_file(CfStr source, MplProgram *out, MplModules *modules, unsigned unit, unsigned depth);

static MplModule *mpl_load_module(MplLex *lex, MplProgram *out, MplModules *modules,
                                  unsigned unit, unsigned depth, MplTok token) {
    int line = token.line;
    CfStr name = token.text;
    bool named = token.kind == MPL_T_ID;
    if (named) {
        for (unsigned i = 1; i < modules->count; i++) {
            MplModule *m = modules->files[i];
            if (!cf_str_eq(m->name, name)) continue;
            if (m->loading) mpl_die(line, "circular require of '%s'", m->path);
            return m;
        }
    }
    char *file = mpl_alloc(name.len + 4);
    size_t n = 0;
    for (size_t i = 0; i < name.len; i++) {
        if (named && name.ptr[i] == ':') {
            file[n++] = '/';
            i++;
        } else file[n++] = name.ptr[i];
    }
    if (named) memcpy(file + n, ".pm", 4);
    char *key = mpl_module_path(modules, unit, named, file, line);
    for (unsigned i = 0; i < modules->count; i++) {
        MplModule *m = modules->files[i];
        if (strcmp(m->path, key)) continue;
        if (m->loading) mpl_die(line, "circular require of '%s'", key);
        if (named && !m->name.len) m->name = name;
        return m;
    }
    if (depth >= 32 || modules->count >= MPL_MAX_FUNCS) mpl_die(line, "module limit exceeded");
    cf_safe_check_read(key, "CFPerl module", line);
    FILE *fp = cf_safe_fopen(key);
    if (!fp) mpl_die(line, "cannot load module '%s'", key);
    long size = fseek(fp, 0, SEEK_END) == 0 ? ftell(fp) : -1;
    if (size < 0 || fseek(fp, 0, SEEK_SET)) {
        fclose(fp);
        mpl_die(line, "cannot size module '%s'", key);
    }
    char *data = mpl_alloc((size_t)size + 1);
    size_t got = fread(data, 1, (size_t)size, fp);
    fclose(fp);
    if (got != (size_t)size || memchr(data, 0, got)) mpl_die(line, "invalid module '%s'", key);
    unsigned id = modules->count++;
    MplModule *m = modules->files[id] = mpl_alloc(sizeof(*m));
    m->path = key;
    if (named) m->name = name;
    m->loading = true;
    mpl_parse_file(cf_str(data, got), out, modules, id, depth + 1);
    m->loading = false;
    cf_micro_diag_set_source("cfperl", modules->files[unit]->path, lex->start);
    return m;
}

static void mpl_directive(MplLex *lex, MplProgram *out, MplModules *modules,
                          unsigned unit, unsigned depth) {
    bool use = MPL_IS(lex->t.text, "use");
    mpl_next(lex);
    MplTok token = lex->t;
    bool named = token.kind == MPL_T_ID && !strchr("$@%", token.text.ptr[0]);
    if (use && !named) mpl_die(token.line, "use expects a module name");
    if (use && MPL_IS(token.text, "lib")) {
        mpl_use_lib(lex, modules);
        return;
    }
    if (!named && (token.kind != MPL_T_STR || token.interpolate || !token.text.len ||
                   memchr(token.text.ptr, 0, token.text.len)))
        mpl_die(token.line, "require expects a module name or constant file path");
    mpl_next(lex);
    if (use && MPL_IS(token.text, "FindBin")) {
        mpl_expect_sym(lex, ";");
        modules->find_bin = true;
        return;
    }
    /* Accept common module boilerplate without loading Perl pragmas. */
    if (use && (MPL_IS(token.text, "strict") || MPL_IS(token.text, "warnings"))) {
        mpl_expect_sym(lex, ";");
        return;
    }
    if (use && (MPL_IS(token.text, "threads") || MPL_IS(token.text, "Thread::Queue"))) {
        if (MPL_IS(token.text, "Thread::Queue")) out->queues = true;
        mpl_expect_sym(lex, ";");
        lex->dynamic = out->threads = true;
        return;
    }
    MplExpr *requested = NULL;
    if (use && !mpl_is_sym(lex, ";")) requested = mpl_literals(lex);
    else mpl_expect_sym(lex, ";");
    if (named && MPL_IS(token.text, "Exporter")) {
        if (requested && requested->nargs) {
            if (requested->nargs != 1 || !MPL_IS(requested->args[0]->text, "import"))
                mpl_die(token.line, "Exporter supports only 'import'");
            mpl_exports(modules, lex->package)->enabled = true;
        }
        return;
    }
    MplModule *target = mpl_load_module(lex, out, modules, unit, depth, token);
    if (use) mpl_import(out, modules, lex->package, token, requested);
    MplModule *m = modules->files[unit];
    m->loads = mpl_grow(m->loads, m->nloads, sizeof(*m->loads));
    m->loads[m->nloads++] = (MplLoad){target, m->ntop, use};
    lex->dynamic = lex->objects = true;
}

/* Static equivalent of loading a unit once. Initialize its use dependencies
 * before its first statement and its requires at the original call sites. */
static void mpl_emit_module(MplModule *m, MplProgram *out) {
    if (m->emitted) return;
    m->emitted = true;
    for (unsigned i = 0; i < m->nloads; i++)
        if (m->loads[i].early) mpl_emit_module(m->loads[i].target, out);
    unsigned pos = 0;
    for (unsigned i = 0; i < m->nloads; i++) {
        MplLoad *load = &m->loads[i];
        if (load->early) continue;
        while (pos < load->at) mpl_push_stmt(&out->top, &out->ntop, m->top[pos++]);
        mpl_emit_module(load->target, out);
    }
    while (pos < m->ntop) mpl_push_stmt(&out->top, &out->ntop, m->top[pos++]);
}

static void mpl_parse_file(CfStr source, MplProgram *out, MplModules *modules, unsigned unit, unsigned depth) {
    MplModule *m = modules->files[unit];
    cf_micro_diag_set_source("cfperl", m->path, source.ptr);
    MplLex lex = {.start = source.ptr, .next = source.ptr, .end = source.ptr + source.len, .line = 1};
    lex.package = CF_STR_LIT("main");
    mpl_next(&lex);
    while (lex.t.kind != MPL_T_EOF) {
        unsigned first = m->ntop;
        if (lex.t.kind == MPL_T_ID && (MPL_IS(lex.t.text, "use") || MPL_IS(lex.t.text, "require"))) {
            mpl_directive(&lex, out, modules, unit, depth);
            continue;
        }
        if (lex.objects && mpl_export_decl(&lex, modules)) continue;
        if (lex.t.kind == MPL_T_ID && MPL_IS(lex.t.text, "package")) {
            mpl_next(&lex);
            if (lex.t.kind != MPL_T_ID || strchr("$@%", lex.t.text.ptr[0]))
                mpl_die(lex.t.line, "expected package name");
            lex.package = lex.t.text;
            lex.dynamic = lex.objects = true;
            mpl_next(&lex);
            mpl_expect_sym(&lex, ";");
        } else if (lex.objects && mpl_is_kw(&lex, "our")) {
            MplStmt *s = mpl_parse_decl(&lex);
            mpl_accept_sym(&lex, ";");
            if (!MPL_IS(s->text, "@ISA")) {
                s->unit = unit;
                s->package = lex.package;
                mpl_push_stmt(&m->top, &m->ntop, s);
                continue;
            }
            if (s->e && s->e->kind == MPL_E_LIST && s->e->nargs == 1) s->e = s->e->args[0];
            if (!s->e || s->e->kind != MPL_E_STR || out->nbases >= MPL_MAX_FUNCS)
                mpl_die(s->line, "expected one literal parent package in @ISA");
            if (MPL_IS(s->e->text, "Exporter")) {
                mpl_exports(modules, lex.package)->enabled = true;
                continue;
            }
            out->bases[out->nbases].name = lex.package;
            out->bases[out->nbases++].parent = s->e->text;
        } else if (lex.t.kind == MPL_T_ID && MPL_IS(lex.t.text, "extern")) mpl_parse_extern(&lex);
        else if (mpl_is_kw(&lex, "sub")) {
            mpl_parse_sub(&lex, out);
            MplSub *sub = &out->subs[out->nsubs - 1];
            if (mpl_import_id(out, sub->package, sub->name) != out->nsubs)
                mpl_die(sub->line, "subroutine conflicts with import '%.*s'", CF_STR_FMT(sub->name));
            sub->unit = unit;
        } else mpl_parse_stmt_into(&lex, &m->top, &m->ntop);
        for (unsigned i = first; i < m->ntop; i++) {
            m->top[i]->unit = unit;
            m->top[i]->package = lex.package;
        }
    }
    /* Calls bind to declarations in their own file. The generated program
     * has one C symbol table, so reject duplicates across units too. */
    for (unsigned i = 0; i < out->nsubs; i++)
        if (out->subs[i].unit == unit && mpl_external(lex.externs, out->subs[i].name))
            mpl_die(out->subs[i].line, "subroutine conflicts with extern declaration");
    for (MplExtern *fn = lex.externs, *next; fn; fn = next) {
        next = fn->next;
        if (mpl_external(out->externs, fn->name))
            mpl_die(fn->line, "duplicate extern '%.*s'", CF_STR_FMT(fn->name));
        fn->next = out->externs;
        out->externs = fn;
    }
    if (unit) {
        if (lex.nrecords) mpl_die(lex.line, "extern structs in modules are unsupported");
        MplStmt *last = m->ntop ? m->top[m->ntop - 1] : NULL;
        if (!last || (m->nloads && m->loads[m->nloads-1].at == m->ntop) || last->kind != MPL_S_EXPR ||
            last->e->kind != MPL_E_NUM || !last->e->num)
            mpl_die(lex.line, "required module must end with 1;");
        m->ntop--;
        return;
    }
    out->records = lex.records;
    out->nrecords = lex.nrecords;
    out->dynamic = lex.dynamic || (!lex.externs && lex.stored_text && (lex.needs_numeric || out->nsubs));
}

void mpl_parse(CfStr source, const char *path, MplProgram *out) {
    mpl_release();
    *out = (MplProgram){0};
    MplModule entry = {.path = path ? path : ".", .loading = true};
    MplModules modules = {.files = {&entry}, .count = 1};
    for (unsigned i = g_cf.inc_dir_count; i; i--)
        mpl_prepend_lib(&modules, cf_str_cstr(g_cf.inc_dirs[i-1]));
    mpl_parse_file(source, out, &modules, 0, 0);
    if (entry.nloads) mpl_emit_module(&entry, out);
    else {
        out->top = entry.top;
        out->ntop = entry.ntop;
    }
}
