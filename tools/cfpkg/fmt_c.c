#define _POSIX_C_SOURCE 200809L
#include "fmt.h"
#include "graph.h"
#include "util.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* Tokens own no source bytes. The spelling arena and token array are per file.
 * Whitespace decisions depend on syntactic roles, never on a rendered line. */
typedef enum { END, WORD, NUMBER, LITERAL, COMMENT, DIRECTIVE, OP } Kind;
typedef enum { NORMAL, PREFIX, POINTER, CALL, CONTROL, CONDITION, SIGNATURE, PROTOTYPE,
               CAST, DECLARATOR, MEMBER, ATTRIBUTE, ATTR_PROTO, BLOCK, INITIALIZER, CASE, LABEL, TERNARY } Role;
typedef struct Token Token;
struct Token {
    char *s;
    Kind kind;
    Role role;
    int lines, aggregate, enumeration, gap, splice, indent_delta;
    Token *pair, *statement_end;
};

static int is(Token *t, const char *s) { return !strcmp(t->s, s); }
static int one(Token *t, const char *words) {
    if (!*t->s || strchr(t->s, ' ')) return 0;
    size_t n = strlen(t->s);
    for (const char *p = words; *p; ) {
        size_t k = strcspn(p, " ");
        if (n == k && !memcmp(t->s, p, k)) return 1;
        p += k + (p[k] != 0);
    }
    return 0;
}

static int ident(int c) {
    return isalnum((unsigned char)c) || c == '_' || c == '$' || (unsigned char)c >= 128;
}

static size_t op_length(const char *p) {
    static const char *ops[] = {"...", "<<=", ">>=", "++", "--", "->", "==", "!=",
        "<=", ">=", "<<", ">>", "&&", "||", "+=", "-=", "*=", "/=", "%=", "&=",
        "|=", "^=", "##", "::", "<:", ":>", "<%", "%>", "%:", NULL};
    for (int i = 0; ops[i]; i++) {
        size_t n = strlen(ops[i]);
        if (!strncmp(p, ops[i], n)) return n;
    }
    return 1;
}

static const char *logical_end(const char *p) {
    while (*p) {
        if (*p == '\\' && p[1] == '\n') p += 2;
        else if (*p == '\\' && p[1] == '\r' && p[2] == '\n') p += 3;
        else if (*p == '\n' || *p == '\r') break;
        else p++;
    }
    return p;
}

static const char *scan(const char *p, Kind *kind) {
    if (*p == '#' || *p == '\\') {
        *kind = DIRECTIVE;
        return logical_end(p);
    }
    if (*p == '/' && p[1] == '/') {
        *kind = COMMENT;
        return logical_end(p);
    }
    if (*p == '/' && p[1] == '*') {
        *kind = COMMENT;
        const char *end = strstr(p + 2, "*/");
        return end ? end + 2 : p + strlen(p);
    }
    const char *q = p;
    if (*p == 'u' && p[1] == '8') q += 2;
    else if (strchr("LuU", *p)) q++;
    if (*q == '"' || *q == '\'') {
        *kind = LITERAL;
        char quote = *q++;
        while (*q) {
            if (*q == '\\' && q[1]) q += 2;
            else if (*q++ == quote) break;
        }
        return q;
    }
    if (isdigit((unsigned char)*p) || (*p == '.' && isdigit((unsigned char)p[1]))) {
        *kind = NUMBER;
        q = p + 1;
        while (ident(*q) || *q == '.' || (*q == '\'' && ident(q[1])) ||
               ((*q == '+' || *q == '-') && strchr("eEpP", q[-1]))) q++;
        return q;
    }
    if (ident(*p)) {
        *kind = WORD;
        while (ident(*p)) p++;
        return p;
    }
    *kind = OP;
    return p + op_length(p);
}

static Token *lex(const char *src, char **arena) {
    size_t cap = 256, n = 1;
    Token *v = malloc(cap * sizeof(*v));
    char *text = *arena = malloc(strlen(src) * 2 + 1);
    if (!v || !text) die("out of memory");
    v[0] = (Token){.s = ""};
    const char *p = src;
    while (*p) {
        const char *before = p;
        int lines = 0;
        while (isspace((unsigned char)*p)) lines += *p++ == '\n';
        if (!*p) break;
        /* Whitespace on both sides of a splice keeps tokens separate. Leave
         * ambiguous splices to the whole-file fallback in format_c. */
        int splice = p != before && !lines && n > 1 && *p == '\\' &&
                     p[1] == '\n' && (p[2] == ' ' || p[2] == '\t');
        if (splice) {
            const char *next = p + 2 + strspn(p + 2, " \t");
            if (!*next || *next == '\n' || *next == '\r') splice = 0;
            else {
                p = next;
                lines = 1;
            }
        }
        if (n + 2 >= cap) {
            cap *= 2;
            v = realloc(v, cap * sizeof(*v));
            if (!v) die("out of memory");
        }
        Token *t = &v[n++];
        *t = (Token){.s = text, .gap = before != p, .lines = lines, .splice = splice};
        const char *end = scan(p, &t->kind);
        memcpy(text, p, end - p);
        text += end - p;
        if (t->kind == COMMENT && p[1] == '/') {
            char *trim = text;
            while (trim[-1] == ' ' || trim[-1] == '\t') trim--;
            /* Don't turn the end of a comment into a line splice. */
            if (trim[-1] != '\\') text = trim;
        }
        *text++ = 0;
        p = end;
    }
    v[n] = v[n+1] = v[0];
    Token *open = NULL;
    for (Token *t = v + 1; t < v + n; t++) {
        if (one(t, "( [ {")) {
            t->pair = open;
            open = t;
        } else if (open && one(t, ") ] }")) {
            Token *prev = open->pair;
            if ((is(open, "(") && is(t, ")")) || (is(open, "[") && is(t, "]")) ||
                (is(open, "{") && is(t, "}"))) {
                t->pair = open;
                open->pair = t;
            } else open->pair = NULL;
            open = prev;
        }
    }
    while (open) {
        Token *prev = open->pair;
        open->pair = NULL;
        open = prev;
    }
    return v;
}

static int named(Token *t, const char *const *names) {
    if (t->kind != WORD || !names) return 0;
    for (; *names; names++)
        if (is(t, *names)) return 1;
    return 0;
}

static int type_word(Token *t, const CStyle *s) {
    /* A project can name a function-like macro that expands to a type. */
    if (is(t, ")") && t->pair) return named(t->pair - 1, s->type_names);
    if (t->kind != WORD) return 0;
    size_t n = strlen(t->s);
    return one(t, "void char short int long float double signed unsigned const static volatile "
                  "restrict register inline struct union enum typedef extern bool _Bool size_t "
                  "ssize_t typeof __typeof__ auto _Atomic") ||
           (n > 2 && !strcmp(t->s + n - 2, "_t")) ||
           (n > 1 && isupper((unsigned char)t->s[0]) && strpbrk(t->s, "abcdefghijklmnopqrstuvwxyz")) ||
           named(t, s->type_names);
}

static int is_cast(Token *t, const CStyle *s) {
    if (!t->pair || (!type_word(t + 1, s) &&
        !((t + 1)->kind == WORD && is(t + 2, "*") && is(t + 3, ")")))) return 0;
    for (Token *a = t + 1; a < t->pair; a++) {
        if (is(a, "(") && a->pair && named(a - 1, s->type_names)) {
            a = a->pair;
            continue;
        }
        if (a->kind != WORD && a->kind != NUMBER && !one(a, "* [ ]")) return 0;
    }
    return 1;
}

static Token *previous_code(Token *t) {
    do t--; while (t->kind == COMMENT);
    return t;
}

static Token *skip_comments(Token *t) {
    while (t->kind == COMMENT) t++;
    return t;
}

static Role paren(Token *t, Token *base, const CStyle *s) {
    Token *p = previous_code(t);
    if (is(p, "__attribute__")) return ATTRIBUTE;
    if (one(p, "asm __asm__ volatile")) return CALL;
    if (one(p, "if for while switch")) return CONDITION;
    if (one(p, "sizeof _Alignof alignof typeof __typeof__ _Static_assert"))
        return CONTROL;
    if (named(p, s->foreach_macros) &&
        (p == base || (p - 1)->role == CONDITION || one(p - 1, "else do"))) return CONDITION;
    if (is(t + 1, "*") && (type_word(p, s) || p->role == POINTER) &&
        t->pair && one(t->pair + 1, "( [")) return DECLARATOR;
    if (p->kind == WORD && !one(p, "return case goto")) {
        /* A loop macro at the start of a statement is a call even when
         * followed by a block. A macro can also name a struct tag. */
        if (p <= base || one(p - 1, "struct union enum else do") || (p - 1)->role == CONDITION)
            return CALL;
        if ((p - 1)->role == PROTOTYPE) return ATTRIBUTE;
        if (t->pair && is(t->pair + 1, "{")) return SIGNATURE;
        if (!is(p - 1, "return") &&
            ((p - 1)->kind == WORD || (p - 1)->role == POINTER) &&
            t->pair && (one(t->pair + 1, "; __attribute__") ||
                        (t->pair[1].kind == WORD && isupper((unsigned char)t->pair[1].s[0])))) {
            if (is(base, "__attribute__") && p > base + 1 &&
                base[1].pair && !base[1].pair[1].lines) return ATTR_PROTO;
            return PROTOTYPE;
        }
        return CALL;
    }
    if (p->role == MEMBER) return MEMBER;
    if (p->role == CALL && is(p, ")") && t->pair) {
        if (is(t->pair + 1, "{")) return SIGNATURE;
        if (is(t->pair + 1, ";") && p->pair && p->pair - 1 > base &&
            (type_word(p->pair - 2, s) || is(p->pair - 2, "*"))) return PROTOTYPE;
    }
    if (p->role == DECLARATOR || is(p, "]") || (is(p, ")") && p->role == NORMAL))
        return p->role == DECLARATOR ? DECLARATOR : CALL;
    return is_cast(t, s) ? CAST : NORMAL;
}

static void classify(Token *v, const CStyle *s) {
    Token *base = v + 1;
    int questions = 0, in_case = 0, members = 0;
    Token *attribute_end = NULL;
    for (Token *t = base; t->kind; t++) {
        Token *p = t - 1;
        if (t->kind == DIRECTIVE || t->kind == COMMENT) {
            if (t == base) base++;
            continue;
        }
        if (one(t, "case default")) {
            t->role = CASE;
            in_case = 1;
        } else if (is(t, "(")) {
            t->role = attribute_end && t < attribute_end ? ATTRIBUTE : paren(t, base, s);
            if (t->role == ATTRIBUTE && is(p, "__attribute__")) attribute_end = t->pair;
            if (members && t->role == DECLARATOR) t->role = MEMBER;
            if (t->pair) t->pair->role = t->role;
        } else if (is(t, "{")) {
            int init = is(p, "=") || p->role == CAST ||
                (p->role == INITIALIZER && is(p, "{")) ||
                (is(p, ",") && t->pair && one(t->pair + 1, ", }"));
            t->role = init ? INITIALIZER : BLOCK;
            if (t->pair) {
                t->pair->role = t->role;
                for (Token *a = base; a < t; a++) {
                    if (one(a, "struct union enum")) t->aggregate = 1;
                    if (is(a, "enum")) t->enumeration = 1;
                    if (a->role == SIGNATURE) t->aggregate = t->enumeration = 0;
                }
                t->pair->aggregate = t->aggregate;
                members += t->aggregate;
            }
        } else if (is(t, "}") && t->aggregate) {
            members--;
        } else if (is(t, "?")) {
            t->role = TERNARY;
            questions++;
        } else if (is(t, ":")) {
            if (questions) {
                t->role = TERNARY;
                questions--;
            } else if (in_case) {
                t->role = CASE;
                in_case = 0;
            } else if (p == base && p->kind == WORD) {
                p->role = t->role = LABEL;
            }
        } else if (one(t, "* & + - ! ~ ++ --")) {
            if (is(t, "*") && (type_word(p, s) || p->role == POINTER ||
                (p > base && one(p - 1, "struct union enum")) ||
                (p->kind == WORD && p == base && isupper((unsigned char)p->s[0]))))
                t->role = POINTER;
            else if (one(t, "! ~") || t == base || p->role == CAST || p->role == PREFIX ||
                     (p->role == CONDITION && is(p, ")")) ||
                     one(p, "return case else do goto") || !p->kind ||
                     (p->kind == OP && !one(p, ") ] } ++ --"))) t->role = PREFIX;
        }
        if (one(t, "; { }") || (is(t, ":") && t->role != TERNARY)) base = t + 1;
    }
}

/* No whitespace policy may fuse two distinct preprocessing tokens. */
static int would_merge(Token *a, Token *b) {
    if (a->kind == WORD && (b->kind == WORD || b->kind == NUMBER || b->kind == LITERAL)) return 1;
    if (a->kind == NUMBER && (b->kind == WORD || b->kind == NUMBER || one(b, ". + -"))) return 1;
    if (a->kind != OP || b->kind != OP) return 0;
    if (is(a, "/") && one(b, "* /")) return 1;
    char pair[8];
    snprintf(pair, sizeof(pair), "%.3s%.3s", a->s, b->s);
    return op_length(pair) > strlen(a->s);
}

static int space(Token *t, const CStyle *s) {
    Token *p = t - 1;
    if (one(t, ": ::") && one(p, ": ::")) return t->gap;
    if (would_merge(p, t)) return 1;
    if (t->kind == COMMENT) return 1;
    if (one(t, ", ; ) ] ->") || one(p, "( [ . ->")) return 0;
    if (p->kind == COMMENT) return 1;
    if (is(t, ".") && !one(p, "{ , =")) return 0;
    if (is(t, "[") && !one(p, "{ , = return")) return 0;
    if (is(t, ":") && (t->role == CASE || t->role == LABEL)) return 0;
    if (t->role == TERNARY) return s->ternary_before;
    if (p->role == TERNARY) return s->ternary_after;
    if (p->role == INITIALIZER && is(p, "{")) return s->initializer_spaces;
    if (t->role == INITIALIZER && is(t, "}")) return s->initializer_spaces;
    if (t->role == POINTER) return p->role != POINTER && s->pointer_left;
    if (p->role == POINTER) return s->pointer_right;
    if (p->role == PREFIX && one(p, "+ -") && is(t, "(")) return s->unary_parens;
    if (p->role == PREFIX && one(p, "! ~") && is(t, "(")) return s->negation_parens;
    if (p->role == PREFIX || (one(t, "++ --") && t->role != PREFIX)) return 0;
    if (is(p, ")") && p->role == CAST) return s->casts || is(t, "(");
    if (is(t, "(")) {
        if (t->role == CALL && named(p, s->tight_calls)) return 0;
        if (t->role == ATTRIBUTE) return 0;
        if (t->role == MEMBER) return s->member_pointers;
        if (t->role == ATTR_PROTO) return s->attributed_prototypes;
        if (is(p, "*")) return s->multiply_parens;
        if (t->role == CALL) return s->calls;
        if (t->role == CONTROL || t->role == CONDITION) return s->controls;
        if (t->role == SIGNATURE) return s->signatures;
        if (t->role == PROTOTYPE) return s->prototypes;
        /* Separate the return type from (*name), but keep (*name)(args) tight. */
        if (t->role == DECLARATOR) return p->role != DECLARATOR;
    }
    return 1;
}

static void indent(FILE *out, int level, int width) {
    if (width) fprintf(out, "%*s", level * width, "");
    else while (level-- > 0) fputc('\t', out);
}

/* Keep the definition's name and parameter list intact. Whitespace between
 * the name and '(' distinguishes an object macro from a function macro.
 * Leave token pasting, stringification and spliced bodies opaque. */
static void directive(FILE *out, const char *text, const CStyle *s) {
    const char *p = text + 1;
    p += strspn(p, " \t");
    if (!s->macro_bodies || strncmp(p, "define", 6) || !strchr(" \t", p[6]) ||
        !p[6] || strpbrk(p, "#\n\r")) {
        fputs(text, out);
        return;
    }
    p += 6;
    p += strspn(p, " \t");
    const char *name = p;
    while (ident(*p)) p++;
    if (*p == '(') {
        const char *end = strchr(p, ')');
        if (!end) {
            fputs(text, out);
            return;
        }
        p = end + 1;
    }
    fputs("#define ", out);
    fwrite(name, 1, p - name, out);
    char *arena;
    Token *v = lex(p, &arena);
    classify(v, s);
    for (Token *t = v + 1; t->kind; t++) {
        Token *prev = t - 1;
        int pad = t == v + 1 || space(t, s);
        if (s->preserve_macro_calls && is(t, "(") && prev->kind == WORD && !named(prev, s->tight_calls) &&
            !strpbrk(prev->s, "abcdefghijklmnopqrstuvwxyz")) pad = t->gap;
        if (pad) fputc(' ', out);
        fputs(t->s, out);
    }
    free(arena);
    free(v);
}

/* Find the first token past a single statement. Don't guess across
 * preprocessor branches or unmatched delimiters. */
static Token *statement_end(Token *t) {
    if (t->statement_end) return t->statement_end;
    if (is(t, "{")) return t->pair ? t->pair + 1 : NULL;
    for (; t->kind && t->kind != DIRECTIVE; t++) {
        if (is(t, ";")) return t + 1;
        if (one(t, ") ] }")) break;
        if (one(t, "( [ {")) {
            if (!t->pair) break;
            t = t->pair;
        }
    }
    return NULL;
}

/* Work backwards so an unbraced loop enclosing an if/else can reuse the
 * whole nested statement's extent without recursive parsing. */
static void mark_bodies(Token *v) {
    Token *t = v + 1;
    while (t->kind) t++;
    while (--t > v) {
        if (t->kind != WORD) continue;
        Token *body = t + 1;
        if (!one(t, "else do")) {
            Token *args = skip_comments(body);
            if (args->role != CONDITION || !is(args, "(") || !args->pair) continue;
            body = args->pair + 1;
        }
        Token *first = skip_comments(body);
        Token *end = statement_end(first);
        if (!end) continue;
        if (!one(first, "{ ;") && !(is(t, "else") && is(first, "if"))) {
            body->indent_delta++;
            end->indent_delta--;
        }
        Token *next = skip_comments(end);
        if (((is(t, "if") && is(next, "else")) || (is(t, "do") && is(next, "while"))) &&
            next->statement_end) end = next->statement_end;
        t->statement_end = end;
    }
}

/* A case label sits one level above its statements. When the label is
 * indented, a switch contributes two levels until its matching brace. */
static int block_indent(Token *open, const CStyle *s) {
    if (!open) return 1;
    Token *p = previous_code(open);
    if (!s->indent_extern && one(p, "\"C\" \"C++\"") && is(previous_code(p), "extern")) return 0;
    return s->cases && open->pair && is(p, ")") && p->pair &&
           is(previous_code(p->pair), "switch") ? 2 : 1;
}

static int starts_line(Token *t, const CStyle *s, int parens, int in_enum) {
    Token *p = t - 1;
    if (p->kind == DIRECTIVE || t->kind == DIRECTIVE || !strncmp(p->s, "//", 2)) return 1;
    if (t->kind == COMMENT) return t->lines > 0;
    if (p->role == BLOCK && is(p, "{")) return !is(t, "}");
    if (is(t, "}") && t->role == BLOCK) return 1;
    if (is(p, ";") && !parens && !one(t, ") }")) return 1;
    if (is(p, ":") && (p->role == CASE || p->role == LABEL)) return 1;
    if (is(p, "}") && p->role == BLOCK) {
        if (one(t, "; ,")) return 0;
        if (is(t, "else")) return s->brace_line;
        if (is(t, "while") && p->pair && is(previous_code(p->pair), "do"))
            return s->brace_line;
        if (!p->aggregate && !one(t, ") ] }")) return 1;
    }
    if (is(t, "{") && t->role == BLOCK) return s->brace_line;
    if (is(p, ",") && in_enum && !parens) return 1;
    return t->lines > 0;
}

void format_c(FILE *out, const char *src, const CStyle *s) {
    char *arena;
    Token *v = lex(src, &arena);
    /* A splice outside a directive may split an identifier or operator. */
    for (Token *t = v + 1; t->kind; t++) {
        if (t->kind == DIRECTIVE && *t->s == '\\') {
            fputs(src, out);
            free(arena);
            free(v);
            return;
        }
    }
    classify(v, s);
    if (s->indent_unbraced) mark_bodies(v);
    int level = 0, parens = 0, control = 0, enum_depth = 0, unbraced = 0;
    size_t column = 0;
    int header_expr = 0;
    for (Token *t = v + 1; t->kind; t++) {
        Token *p = t - 1;
        int init = t->role == INITIALIZER;
        int close = is(t, "}");
        int open = is(t, "{");
        unbraced += t->indent_delta;
        if (close && enum_depth == level) enum_depth = 0;
        if (close) {
            level -= block_indent(t->pair, s);
            if (level < 0) level = 0; /* unmatched brace in a fragment */
        }
        /* Headers can contain statement fragments outside a function. Their
         * parentheses may be part of a client macro convention. */
        if (!level && s->preserve_header_expressions) {
            if (one(t, "if for while switch") || (t->kind == WORD && is(t + 1, "=") &&
                (!p->kind || p->kind == COMMENT || one(p, "; }")))) header_expr = 1;
            if (one(t, "; { }")) header_expr = 0;
        }
        int line = t->splice || starts_line(t, s, parens, level && enum_depth == level);
        /* Break at argument boundaries, logical operators and ternary arms.
         * Measure the next run of tokens before deciding where to wrap. */
        int wrap = 0;
        if (s->width && !line && ((parens && is(p, ",")) || one(t, "&& ||") ||
                                  t->role == TERNARY)) {
            size_t end = column;
            for (Token *a = t; a->kind && end <= (size_t)s->width; a++) {
                if (a > t && (a->lines || one(a, "&& ||") || a->role == TERNARY)) break;
                end += strlen(a->s) + space(a, s);
                if (one(a, ", ; { }")) break;
            }
            if (end > (size_t)s->width) wrap = line = 1;
        }
        if (line && p->kind) {
            if (t->splice) fputs(" \\", out);
            fputc('\n', out);
            if (t->lines > 1) fputc('\n', out);
            int depth = level + unbraced;
            if (t->kind == DIRECTIVE || (t->role == LABEL && !s->labels)) depth = 0;
            else if (t->role == CASE && depth) depth--;
            else if (parens && !is(t, ")")) depth += control ? s->condition : s->continuation;
            else if (wrap || t->splice || one(t, "&& ||") || one(p, "&& ||") ||
                     t->role == TERNARY || (t->kind == LITERAL &&
                     (p->kind == LITERAL || is(p, "=")))) depth += s->continuation;
            indent(out, depth, s->indent);
            column = depth * (s->indent ? s->indent : 8);
        } else if (p->kind && !(open && init && p->role == CAST) &&
                   !(close && is(p, "{")) &&
                   (header_expr && is(t, "(") ? t->gap : space(t, s))) {
            fputc(' ', out);
            column++;
        }
        if (t->kind == DIRECTIVE) directive(out, t->s, s);
        else fputs(t->s, out);
        const char *last = strrchr(t->s, '\n');
        column = last ? strlen(last + 1) : column + strlen(t->s);
        if (open) level += block_indent(t, s);
        if (t->enumeration) enum_depth = level;
        if (is(t, "(")) {
            if (!parens) control = t->role == CONTROL || t->role == CONDITION;
            parens++;
        } else if (is(t, ")") && parens) parens--;
    }
    if (v[1].kind) fputc('\n', out);
    free(arena);
    free(v);
}
