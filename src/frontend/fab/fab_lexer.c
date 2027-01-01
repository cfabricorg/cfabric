#include "fab.h"
#include <ctype.h>
#include <stdlib.h>

static void push_tok(FabTok **toks, uint32_t *cnt, uint32_t *cap, FabTok t) {
    if (*cnt >= *cap) {
        *cap = *cap ? *cap * 2 : 512;
        *toks = (FabTok *)realloc(*toks, (*cap) * sizeof(FabTok));
        if (!*toks) cf_die((int)t.line, "fab: out of memory in lexer");
    }
    (*toks)[(*cnt)++] = t;
}

static FabTokKind paired_operator(const char **p, char suffix, FabTokKind single, FabTokKind pair) {
    if (**p != suffix) return single;
    (*p)++;
    return pair;
}

/* AUDIT[ORANGE] FAB-19 (source): truncates at 127B, no exponent lexing or overflow check */
static const char *scan_number(FabTok *tok) {
    const char *p = tok->ptr;
    char buf[128];
    size_t len = 0;
    bool hex = p[0] == '0' && (p[1] == 'x' || p[1] == 'X');
    bool floating = false;
    if (hex) {
        buf[len++] = *p++;
        buf[len++] = *p++;
    }
    /* Scan the full token even if the conversion buffer fills. */
    for (;; p++) {
        unsigned char c = *p;
        if ((c < '0' || c > '9') && !(hex ? isxdigit(c) : isdigit(c))) {
            if (c == '_') continue;
            if (hex || floating || c != '.' || !isdigit((unsigned char)p[1])) break;
            floating = true;
        }
        if (len < sizeof(buf) - 1) buf[len++] = *p;
    }
    buf[len] = '\0';
    if (floating) {
        tok->kind = FAB_FLOAT;
        tok->fval = strtod(buf, NULL);
    } else {
        tok->kind = FAB_INT;
        tok->ival = (int64_t)strtoull(buf, NULL, 0);
    }
    return p;
}

static const char *scan_string(FabTok *tok) {
    tok->ptr++;
    const char *p = tok->ptr;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) p++;
        p++;
    }
    tok->kind = FAB_STR;
    tok->len = (uint32_t)(p - tok->ptr);
    /* AUDIT[RED] FAB-13 (verified): unterminated string literal silently accepted to EOF */
    return *p == '"' ? p + 1 : p;
}

void fab_lex(const char *src, FabTok **out_toks, uint32_t *out_count) {
    FabTok *toks = NULL;
    uint32_t cnt = 0, cap = 0;
    int indent_stack[64];
    int indent_sp = 0;
    indent_stack[0] = 0;

    const char *p = src;
    uint32_t line = 1;
    bool has_token = false;
    int indent = 0;
    int group_depth = 0;

    while (*p) {
        const char *start = p++;
        int depth_before_token = group_depth;
        FabTok tok = {.line = line, .ptr = start};
        switch (*start) {
        case ' ':
        case '\t':
            if (!has_token) indent += *start == '\t' ? 4 : 1;
            continue;
        case '\r':
            indent = 0;
            continue;
        case '\n':
            if (has_token && group_depth == 0) {
                push_tok(&toks, &cnt, &cap, (FabTok){FAB_NEWLINE, line, start, 1, 0, 0});
            }
            line++;
            indent = 0;
            has_token = false;
            continue;
        case '/':
            if (*p != '/') {
                tok.kind = paired_operator(&p, '=', FAB_SLASH, FAB_SLASHEQ);
                break;
            }
            /* fall through */
        case '#':
            while (*p && *p != '\n') p++;
            continue;
        case '(': tok.kind = FAB_LPAREN; group_depth++; break;
        case ')': tok.kind = FAB_RPAREN; if (group_depth > 0) group_depth--; break;
        case '[': tok.kind = FAB_LBRACK; group_depth++; break;
        /* AUDIT[ORANGE] FAB-20 (source): group_depth does not match '(' vs '[' kinds */
        case ']': tok.kind = FAB_RBRACK; if (group_depth > 0) group_depth--; break;
        case ',': tok.kind = FAB_COMMA; break;
        case '|': tok.kind = FAB_PIPE; break;
        case '%': tok.kind = FAB_PERCENT; break;
        case ':': tok.kind = paired_operator(&p, '=', FAB_COLON, FAB_COLONEQ); break;
        case '*': tok.kind = paired_operator(&p, '=', FAB_STAR, FAB_STAREQ); break;
        case '=': tok.kind = paired_operator(&p, '=', FAB_EQ, FAB_EQEQ); break;
        case '<': tok.kind = paired_operator(&p, '=', FAB_LT, FAB_LE); break;
        case '>': tok.kind = paired_operator(&p, '=', FAB_GT, FAB_GE); break;
        case '!': tok.kind = paired_operator(&p, '=', FAB_BANG, FAB_NEQ); break;
        case '?': tok.kind = paired_operator(&p, '?', FAB_QMARK, FAB_QMARKQMARK); break;
        case '+':
            if (*p == '+') { tok.kind = FAB_PLUSPLUS; p++; }
            else tok.kind = paired_operator(&p, '=', FAB_PLUS, FAB_PLUSEQ);
            break;
        case '-':
            switch (*p) {
            case '-': tok.kind = FAB_MINUSMINUS; p++; break;
            case '=': tok.kind = FAB_MINUSEQ; p++; break;
            case '>': tok.kind = FAB_ARROW; p++; break;
            default: tok.kind = FAB_MINUS; break;
            }
            break;
        case '.':
            tok.kind = FAB_DOT;
            if (*p == '.') {
                p++;
                switch (*p) {
                case '.': tok.kind = FAB_ELLIPSIS; p++; break;
                case '=': tok.kind = FAB_DOTDOTEQ; p++; break;
                /* AUDIT[GREY] FAB-24 (source): '..' and '..<' both lex as FAB_DOTDOT */
                case '<': tok.kind = FAB_DOTDOT; p++; break;
                default: tok.kind = FAB_DOTDOT; break;
                }
            }
            break;
        case '"': p = scan_string(&tok); break;
        default:
            if (isalpha((unsigned char)*start) || *start == '_') {
                while (isalnum((unsigned char)*p) || *p == '_') p++;
                tok.kind = FAB_IDENT;
            } else if (isdigit((unsigned char)*start)) {
                p = scan_number(&tok);
            }
            break;
        }

        /* A delimiter changes nesting after the indentation decision. */
        if (!has_token && depth_before_token == 0) {
            if (indent > indent_stack[indent_sp]) {
                if (indent_sp + 1 >= 64) cf_die((int)line, "fab: indentation too deep");
                indent_stack[++indent_sp] = indent;
                push_tok(&toks, &cnt, &cap, (FabTok){FAB_INDENT, line, start, 0, 0, 0});
            } else {
                while (indent < indent_stack[indent_sp]) {
                    indent_sp--;
                    push_tok(&toks, &cnt, &cap, (FabTok){FAB_DEDENT, line, start, 0, 0, 0});
                }
                if (indent != indent_stack[indent_sp]) cf_die((int)line, "fab: inconsistent indentation");
            }
        }
        has_token = true;

        if (tok.kind == FAB_EOF) cf_die((int)line, "fab: unexpected character '%c'", *start);
        if (tok.kind != FAB_STR) tok.len = (uint32_t)(p - start);
        push_tok(&toks, &cnt, &cap, tok);
    }

    while (indent_sp > 0) {
        indent_sp--;
        push_tok(&toks, &cnt, &cap, (FabTok){FAB_DEDENT, line, p, 0, 0, 0});
    }
    push_tok(&toks, &cnt, &cap, (FabTok){FAB_EOF, line, p, 0, 0, 0});
    *out_toks = toks;
    *out_count = cnt;
}
