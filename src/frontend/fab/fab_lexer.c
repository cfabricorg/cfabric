#include "fab.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static void push_tok(FabTok **toks, uint32_t *cnt, uint32_t *cap, FabTok t) {
    if (*cnt >= *cap) {
        *cap = *cap ? *cap * 2 : 512;
        *toks = (FabTok *)realloc(*toks, (*cap) * sizeof(FabTok));
        if (!*toks) cf_die((int)t.line, "fab: out of memory in lexer");
    }
    (*toks)[(*cnt)++] = t;
}

static FabTokKind paired_operator(char next, char suffix, FabTokKind single, FabTokKind pair, uint32_t *len) {
    if (next != suffix) return single;
    *len = 2;
    return pair;
}

void fab_lex(const char *src, FabTok **out_toks, uint32_t *out_count) {
    FabTok *toks = NULL;
    uint32_t cnt = 0, cap = 0;
    int indent_stack[64];
    int indent_sp = 0;
    indent_stack[0] = 0;

    const char *p = src;
    uint32_t line = 1;
    bool at_line_start = true;
    int paren_depth = 0;

    while (*p) {
        if (at_line_start) {
            int indent = 0;
            while (*p == ' ' || *p == '\t') {
                indent += (*p == '\t') ? 4 : 1;
                p++;
            }
            if (*p == '\n') { p++; line++; continue; }
            if (*p == '\r') { p++; continue; }
            if ((p[0] == '/' && p[1] == '/') || *p == '#') {
                while (*p && *p != '\n') p++;
                continue;
            }
            if (*p == '\0') break;
            if (paren_depth == 0) {
                if (indent > indent_stack[indent_sp]) {
                    if (indent_sp + 1 >= 64) cf_die((int)line, "fab: indentation too deep");
                    indent_stack[++indent_sp] = indent;
                    push_tok(&toks, &cnt, &cap, (FabTok){FAB_INDENT, line, p, 0, 0, 0});
                } else {
                    while (indent < indent_stack[indent_sp]) {
                        indent_sp--;
                        push_tok(&toks, &cnt, &cap, (FabTok){FAB_DEDENT, line, p, 0, 0, 0});
                    }
                    if (indent != indent_stack[indent_sp]) {
                        cf_die((int)line, "fab: inconsistent indentation");
                    }
                }
            }
            at_line_start = false;
        }

        if (*p == ' ' || *p == '\t' || *p == '\r') { p++; continue; }
        if (*p == '\n') {
            if (paren_depth == 0 && cnt > 0 && toks[cnt - 1].kind != FAB_NEWLINE &&
                toks[cnt - 1].kind != FAB_INDENT && toks[cnt - 1].kind != FAB_DEDENT) {
                push_tok(&toks, &cnt, &cap, (FabTok){FAB_NEWLINE, line, p, 1, 0, 0});
            }
            p++;
            line++;
            at_line_start = true;
            continue;
        }
        if ((p[0] == '/' && p[1] == '/') || *p == '#') {
            while (*p && *p != '\n') p++;
            continue;
        }

        if (isalpha((unsigned char)*p) || *p == '_') {
            const char *st = p;
            while (isalnum((unsigned char)*p) || *p == '_') p++;
            push_tok(&toks, &cnt, &cap, (FabTok){FAB_IDENT, line, st, (uint32_t)(p - st), 0, 0});
            continue;
        }

        if (isdigit((unsigned char)*p)) {
            const char *st = p;
            bool is_float = false;
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
                p += 2;
                while (isxdigit((unsigned char)*p) || *p == '_') p++;
            } else {
                while (isdigit((unsigned char)*p) || *p == '_') p++;
                if (*p == '.' && isdigit((unsigned char)p[1])) {
                    is_float = true;
                    p++;
                    while (isdigit((unsigned char)*p) || *p == '_') p++;
                }
            }
            char buf[128];
            size_t bi = 0;
            for (const char *q = st; q < p && bi + 1 < sizeof(buf); q++) {
                if (*q != '_') buf[bi++] = *q;
            }
            buf[bi] = '\0';
            if (is_float) {
                push_tok(&toks, &cnt, &cap, (FabTok){FAB_FLOAT, line, st, (uint32_t)(p - st), 0, strtod(buf, NULL)});
            } else {
                push_tok(&toks, &cnt, &cap, (FabTok){FAB_INT, line, st, (uint32_t)(p - st), (int64_t)strtoull(buf, NULL, 0), 0});
            }
            continue;
        }

        if (*p == '"') {
            p++;
            const char *st = p;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p++;
                p++;
            }
            uint32_t len = (uint32_t)(p - st);
            if (*p == '"') p++;
            push_tok(&toks, &cnt, &cap, (FabTok){FAB_STR, line, st, len, 0, 0});
            continue;
        }

        FabTokKind k;
        uint32_t len = 1;
        switch (*p) {
        case '(': k = FAB_LPAREN; paren_depth++; break;
        case ')': k = FAB_RPAREN; if (paren_depth > 0) paren_depth--; break;
        case '[': k = FAB_LBRACK; paren_depth++; break;
        case ']': k = FAB_RBRACK; if (paren_depth > 0) paren_depth--; break;
        case ',': k = FAB_COMMA; break;
        case '|': k = FAB_PIPE; break;
        case '%': k = FAB_PERCENT; break;
        case ':': k = paired_operator(p[1], '=', FAB_COLON, FAB_COLONEQ, &len); break;
        case '*': k = paired_operator(p[1], '=', FAB_STAR, FAB_STAREQ, &len); break;
        case '/': k = paired_operator(p[1], '=', FAB_SLASH, FAB_SLASHEQ, &len); break;
        case '=': k = paired_operator(p[1], '=', FAB_EQ, FAB_EQEQ, &len); break;
        case '<': k = paired_operator(p[1], '=', FAB_LT, FAB_LE, &len); break;
        case '>': k = paired_operator(p[1], '=', FAB_GT, FAB_GE, &len); break;
        case '!': k = paired_operator(p[1], '=', FAB_BANG, FAB_NEQ, &len); break;
        case '?': k = paired_operator(p[1], '?', FAB_QMARK, FAB_QMARKQMARK, &len); break;
        case '+':
            if (p[1] == '+') { k = FAB_PLUSPLUS; len = 2; }
            else k = paired_operator(p[1], '=', FAB_PLUS, FAB_PLUSEQ, &len);
            break;
        case '-':
            switch (p[1]) {
            case '-': k = FAB_MINUSMINUS; len = 2; break;
            case '=': k = FAB_MINUSEQ; len = 2; break;
            case '>': k = FAB_ARROW; len = 2; break;
            default: k = FAB_MINUS; break;
            }
            break;
        case '.':
            k = FAB_DOT;
            if (p[1] == '.') {
                switch (p[2]) {
                case '.': k = FAB_ELLIPSIS; len = 3; break;
                case '=': k = FAB_DOTDOTEQ; len = 3; break;
                default: k = FAB_DOTDOT; len = 2; break;
                }
            }
            break;
        default: cf_die((int)line, "fab: unexpected character '%c'", *p);
        }
        push_tok(&toks, &cnt, &cap, (FabTok){k, line, p, len, 0, 0});
        p += len;
    }

    while (indent_sp > 0) {
        indent_sp--;
        push_tok(&toks, &cnt, &cap, (FabTok){FAB_DEDENT, line, p, 0, 0, 0});
    }
    push_tok(&toks, &cnt, &cap, (FabTok){FAB_EOF, line, p, 0, 0, 0});
    *out_toks = toks;
    *out_count = cnt;
}
