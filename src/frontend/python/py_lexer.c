#include "py_internal.h"
#include "cf_str.h"
#include "frontend/diag.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static void tv_push(PyTokenVec *tv, PyToken tok) {
    if (tv->count == tv->cap) {
        size_t ncap = tv->cap ? tv->cap * 2 : 128;
        PyToken *grown = (PyToken *)realloc(tv->items, ncap * sizeof(*grown));
        if (!grown) cf_micro_diag_error_at(tok.line, tok.col, "python: out of memory");
        tv->items = grown;
        tv->cap = ncap;
    }
    tv->items[tv->count++] = tok;
}

static PyTokKind lookup_kw(const char *s, size_t n) {
    static const struct {
        CfStr kw;
        PyTokKind kind;
    } k_keywords[] = {
        { CF_STR_INIT("if"),       PY_TOK_KW_IF },
        { CF_STR_INIT("in"),       PY_TOK_KW_IN },
        { CF_STR_INIT("or"),       PY_TOK_KW_OR },
        { CF_STR_INIT("as"),       PY_TOK_KW_AS },
        { CF_STR_INIT("def"),      PY_TOK_KW_DEF },
        { CF_STR_INIT("for"),      PY_TOK_KW_FOR },
        { CF_STR_INIT("and"),      PY_TOK_KW_AND },
        { CF_STR_INIT("not"),      PY_TOK_KW_NOT },
        { CF_STR_INIT("try"),      PY_TOK_KW_TRY },
        { CF_STR_INIT("elif"),     PY_TOK_KW_ELIF },
        { CF_STR_INIT("else"),     PY_TOK_KW_ELSE },
        { CF_STR_INIT("pass"),     PY_TOK_KW_PASS },
        { CF_STR_INIT("True"),     PY_TOK_KW_TRUE },
        { CF_STR_INIT("None"),     PY_TOK_KW_NONE },
        { CF_STR_INIT("from"),     PY_TOK_KW_FROM },
        { CF_STR_INIT("with"),     PY_TOK_KW_WITH },
        { CF_STR_INIT("while"),    PY_TOK_KW_WHILE },
        { CF_STR_INIT("break"),    PY_TOK_KW_BREAK },
        { CF_STR_INIT("False"),    PY_TOK_KW_FALSE },
        { CF_STR_INIT("class"),    PY_TOK_KW_CLASS },
        { CF_STR_INIT("yield"),    PY_TOK_KW_YIELD },
        { CF_STR_INIT("raise"),    PY_TOK_KW_RAISE },
        { CF_STR_INIT("return"),   PY_TOK_KW_RETURN },
        { CF_STR_INIT("assert"),   PY_TOK_KW_ASSERT },
        { CF_STR_INIT("import"),   PY_TOK_KW_IMPORT },
        { CF_STR_INIT("global"),   PY_TOK_KW_GLOBAL },
        { CF_STR_INIT("lambda"),   PY_TOK_KW_LAMBDA },
        { CF_STR_INIT("except"),   PY_TOK_KW_EXCEPT },
        { CF_STR_INIT("finally"),  PY_TOK_KW_FINALLY },
        { CF_STR_INIT("continue"), PY_TOK_KW_CONTINUE },
        { CF_STR_INIT("nonlocal"), PY_TOK_KW_NONLOCAL },
    };
    if (n < 2 || n > 8) return PY_TOK_IDENT;
    static uint8_t s_slots[64];
    static bool s_ready = false;
    if (!s_ready) {
        cf_str_index_build(s_slots, sizeof(s_slots) - 1, k_keywords,
                           sizeof(k_keywords[0]),
                           sizeof(k_keywords) / sizeof(k_keywords[0]));
        s_ready = true;
    }
    int idx = cf_str_index_find(s_slots, sizeof(s_slots) - 1, k_keywords,
                                sizeof(k_keywords[0]), cf_str(s, n));
    return idx >= 0 ? k_keywords[idx].kind : PY_TOK_IDENT;
}

static char *decode_string(const char *p, size_t len, size_t *out_len, int line, int col) {
    char *buf = (char *)malloc(len + 1);
    if (!buf) cf_micro_diag_error_at(line, col, "python: out of memory");
    size_t w = 0;
    for (size_t i = 0; i < len; i++) {
        if (p[i] == '\\' && i + 1 < len) {
            i++;
            switch (p[i]) {
            case 'n': buf[w++] = '\n'; break;
            case 't': buf[w++] = '\t'; break;
            case 'r': buf[w++] = '\r'; break;
            case '\\': buf[w++] = '\\'; break;
            case '\'': buf[w++] = '\''; break;
            case '"': buf[w++] = '"'; break;
            case '0': buf[w++] = '\0'; break;
            /* AUDIT[RED] PY-08 (verified): strips backslash on unknown escapes (\d -> d) */
            default: buf[w++] = p[i]; break;
            }
        } else {
            buf[w++] = p[i];
        }
    }
    buf[w] = '\0';
    *out_len = w;
    return buf;
}

void py_lex(const char *source, const char *path, PyTokenVec *out) {
    (void)path;
    memset(out, 0, sizeof(*out));
    int indent_stack[128];
    int indent_top = 0;
    indent_stack[0] = 0;

    int paren_depth = 0;
    bool at_line_start = true;
    int line = 1;
    const char *line_start = source;
    const char *p = source;

    while (*p) {
        if (at_line_start && paren_depth == 0) {
            int col_indent = 0;
            const char *q = p;
            while (*q == ' ' || *q == '\t') {
                col_indent += (*q == '\t') ? (8 - (col_indent % 8)) : 1;
                q++;
            }
            if (*q == '\r') q++;
            if (*q == '\n') {
                p = q + 1;
                line++;
                line_start = p;
                continue;
            }
            if (*q == '#') {
                while (*q && *q != '\n') q++;
                p = q;
                continue;
            }
            if (*q == '\0') {
                p = q;
                break;
            }
            p = q;
            at_line_start = false;
            int col = (int)(p - line_start) + 1;
            if (col_indent > indent_stack[indent_top]) {
                if (indent_top + 1 >= 128)
                    cf_micro_diag_error_at(line, col, "python: indentation nested too deeply");
                indent_stack[++indent_top] = col_indent;
                tv_push(out, (PyToken){.kind = PY_TOK_INDENT, .line = line, .col = col});
            } else {
                while (col_indent < indent_stack[indent_top]) {
                    indent_top--;
                    tv_push(out, (PyToken){.kind = PY_TOK_DEDENT, .line = line, .col = col});
                }
                if (col_indent != indent_stack[indent_top])
                    cf_micro_diag_error_at(line, col, "python: inconsistent indentation");
            }
        }

        if (*p == ' ' || *p == '\t' || *p == '\r') {
            p++;
            continue;
        }
        if (*p == '\\' && (p[1] == '\n' || (p[1] == '\r' && p[2] == '\n'))) {
            p += (p[1] == '\r') ? 3 : 2;
            line++;
            line_start = p;
            continue;
        }
        if (*p == '\n') {
            int col = (int)(p - line_start) + 1;
            p++;
            line++;
            line_start = p;
            if (paren_depth == 0) {
                if (out->count > 0 && out->items[out->count - 1].kind != PY_TOK_NEWLINE &&
                    out->items[out->count - 1].kind != PY_TOK_INDENT &&
                    out->items[out->count - 1].kind != PY_TOK_DEDENT) {
                    tv_push(out, (PyToken){.kind = PY_TOK_NEWLINE, .line = line - 1, .col = col});
                }
                at_line_start = true;
            }
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n') p++;
            continue;
        }

        int col = (int)(p - line_start) + 1;
        /* f-string prefix check must run before identifier lexing */
        /* AUDIT[RED] PY-07 (source): duplicate f-string block; r/b/u/rf prefixes below are dead code */
        if ((*p == 'f' || *p == 'F') && (p[1] == '\'' || p[1] == '"')) {
            p++;
            char quote = *p;
            bool triple = (p[1] == quote && p[2] == quote);
            p += triple ? 3 : 1;
            const char *start = p;
            while (*p) {
                if (*p == '\n') { line++; line_start = p + 1; }
                if (*p == '\\' && p[1]) { p += 2; continue; }
                if (triple) {
                    if (p[0] == quote && p[1] == quote && p[2] == quote) break;
                } else {
                    if (*p == quote) break;
                }
                p++;
            }
            size_t raw_len = (size_t)(p - start);
            if (triple && p[0] == quote && p[1] == quote && p[2] == quote) p += 3;
            else if (!triple && *p == quote) p += 1;
            else cf_micro_diag_error_at(line, col, "python: unterminated f-string literal");
            size_t slen = 0;
            char *decoded = decode_string(start, raw_len, &slen, line, col);
            tv_push(out, (PyToken){.kind = PY_TOK_STR, .text = start, .len = raw_len,
                                   .str_val = decoded, .str_len = slen, .int_val = 1,
                                   .line = line, .col = col});
            continue;
        }
        /* Identifier / keyword */
        if (isalpha((unsigned char)*p) || *p == '_') {
            const char *start = p;
            while (isalnum((unsigned char)*p) || *p == '_') p++;
            size_t len = (size_t)(p - start);
            PyTokKind kw = lookup_kw(start, len);
            tv_push(out, (PyToken){.kind = kw, .text = start, .len = len, .line = line, .col = col});
            continue;
        }
        /* Number literal (int or float) */
        if (isdigit((unsigned char)*p) || (*p == '.' && isdigit((unsigned char)p[1]))) {
            const char *start = p;
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X' || p[1] == 'b' || p[1] == 'B' || p[1] == 'o' || p[1] == 'O')) {
                int base = (p[1] == 'x' || p[1] == 'X') ? 16 : (p[1] == 'b' || p[1] == 'B') ? 2 : 8;
                p += 2;
                int64_t val = 0;
                while (*p) {
                    if (*p == '_') { p++; continue; }
                    int d = -1;
                    if (*p >= '0' && *p <= '9') d = *p - '0';
                    else if (base == 16 && *p >= 'a' && *p <= 'f') d = 10 + *p - 'a';
                    else if (base == 16 && *p >= 'A' && *p <= 'F') d = 10 + *p - 'A';
                    if (d < 0 || d >= base) break;
                    val = val < 0 || val > (INT64_MAX - d) / base ? -1 : val * base + d;
                    p++;
                }
                tv_push(out, (PyToken){.kind = PY_TOK_INT, .text = start, .len = (size_t)(p - start),
                                       .int_val = val, .line = line, .col = col});
                continue;
            }
            bool is_float = false;
            while (isdigit((unsigned char)*p) || *p == '_') p++;
            if (*p == '.') {
                is_float = true;
                p++;
                while (isdigit((unsigned char)*p) || *p == '_') p++;
            }
            if (*p == 'e' || *p == 'E') {
                is_float = true;
                p++;
                if (*p == '+' || *p == '-') p++;
                while (isdigit((unsigned char)*p) || *p == '_') p++;
            }
            if (is_float) {
                char numbuf[128];
                size_t w = 0;
                for (const char *q = start; q < p && w + 1 < sizeof(numbuf); q++) {
                    if (*q != '_') numbuf[w++] = *q;
                }
                numbuf[w] = '\0';
                double fval = strtod(numbuf, NULL);
                tv_push(out, (PyToken){.kind = PY_TOK_FLOAT, .text = start, .len = (size_t)(p - start),
                                       .float_val = fval, .line = line, .col = col});
            } else {
                int64_t val = 0;
                for (const char *q = start; q < p; q++) {
                    if (*q == '_') continue;
                    int d = *q - '0';
                    val = val < 0 || val > (INT64_MAX - d) / 10 ? -1 : val * 10 + d;
                }
                tv_push(out, (PyToken){.kind = PY_TOK_INT, .text = start, .len = (size_t)(p - start),
                                       .int_val = val, .line = line, .col = col});
            }
            continue;
        }
        /* Semicolon statement separator */
        if (*p == ';') {
            tv_push(out, (PyToken){.kind = PY_TOK_NEWLINE, .line = line, .col = col});
            p++;
            continue;
        }
        /* String literal (single, double, triple-quoted, optional f/b/r/u prefix) */
        if (*p == '\'' || *p == '"' ||
            ((*p == 'f' || *p == 'F' || *p == 'b' || *p == 'B' ||
              *p == 'r' || *p == 'R' || *p == 'u' || *p == 'U') &&
             (p[1] == '\'' || p[1] == '"')) ||
            (((*p == 'r' || *p == 'R') && (p[1] == 'b' || p[1] == 'B' || p[1] == 'f' || p[1] == 'F')) &&
             (p[2] == '\'' || p[2] == '"')) ||
            (((*p == 'b' || *p == 'B' || *p == 'f' || *p == 'F') && (p[1] == 'r' || p[1] == 'R')) &&
             (p[2] == '\'' || p[2] == '"'))) {
            bool is_fstr = false, is_raw = false;
            while (*p == 'f' || *p == 'F' || *p == 'b' || *p == 'B' ||
                   *p == 'r' || *p == 'R' || *p == 'u' || *p == 'U') {
                if (*p == 'f' || *p == 'F') is_fstr = true;
                if (*p == 'r' || *p == 'R') is_raw = true;
                p++;
            }
            char quote = *p;
            bool triple = (p[1] == quote && p[2] == quote);
            p += triple ? 3 : 1;
            const char *start = p;
            while (*p) {
                if (*p == '\n') { line++; line_start = p + 1; }
                if (*p == '\\' && p[1]) { p += 2; continue; }
                if (triple) {
                    if (p[0] == quote && p[1] == quote && p[2] == quote) break;
                } else {
                    if (*p == quote) break;
                }
                p++;
            }
            size_t raw_len = (size_t)(p - start);
            if (triple && p[0] == quote && p[1] == quote && p[2] == quote) p += 3;
            else if (!triple && *p == quote) p += 1;
            else cf_micro_diag_error_at(line, col, "python: unterminated string literal");
            size_t slen = 0;
            char *decoded;
            if (is_raw) {
                decoded = (char *)malloc(raw_len + 1);
                memcpy(decoded, start, raw_len);
                decoded[raw_len] = '\0';
                slen = raw_len;
            } else {
                decoded = decode_string(start, raw_len, &slen, line, col);
            }
            tv_push(out, (PyToken){.kind = PY_TOK_STR, .text = start, .len = raw_len,
                                   .str_val = decoded, .str_len = slen,
                                   .int_val = is_fstr ? 1 : 0,
                                   .line = line, .col = col});
            continue;
        }

        /* Multi-char operators */
        if (p[0] == '/' && p[1] == '/' && p[2] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_DBLSLASHEQ, .line = line, .col = col}); p += 3; continue; }
        if (p[0] == '<' && p[1] == '<' && p[2] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_LSHIFTEQ, .line = line, .col = col}); p += 3; continue; }
        if (p[0] == '>' && p[1] == '>' && p[2] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_RSHIFTEQ, .line = line, .col = col}); p += 3; continue; }
        if (p[0] == '-' && p[1] == '>') { tv_push(out, (PyToken){.kind = PY_TOK_ARROW, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '/' && p[1] == '/') { tv_push(out, (PyToken){.kind = PY_TOK_DBLSLASH, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '*' && p[1] == '*' && p[2] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_DBLSTAREQ, .line = line, .col = col}); p += 3; continue; }
        if (p[0] == '*' && p[1] == '*') { tv_push(out, (PyToken){.kind = PY_TOK_DBLSTAR, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '<' && p[1] == '<') { tv_push(out, (PyToken){.kind = PY_TOK_LSHIFT, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '>' && p[1] == '>') { tv_push(out, (PyToken){.kind = PY_TOK_RSHIFT, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '=' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_EQEQ, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '!' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_NEQ, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '<' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_LE, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '>' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_GE, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '+' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_PLUSEQ, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '-' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_MINUSEQ, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '*' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_STAREQ, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '/' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_SLASHEQ, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '%' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_PERCENTEQ, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '&' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_AMPEQ, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '|' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_PIPEEQ, .line = line, .col = col}); p += 2; continue; }
        if (p[0] == '^' && p[1] == '=') { tv_push(out, (PyToken){.kind = PY_TOK_CARETEQ, .line = line, .col = col}); p += 2; continue; }

        PyTokKind k = PY_TOK_EOF;
        switch (*p) {
        case '(': k = PY_TOK_LPAREN; paren_depth++; break;
        case ')': k = PY_TOK_RPAREN; if (paren_depth > 0) paren_depth--; break;
        case '[': k = PY_TOK_LBRACKET; paren_depth++; break;
        case ']': k = PY_TOK_RBRACKET; if (paren_depth > 0) paren_depth--; break;
        case '{': k = PY_TOK_LBRACE; paren_depth++; break;
        case '}': k = PY_TOK_RBRACE; if (paren_depth > 0) paren_depth--; break;
        case ':': k = PY_TOK_COLON; break;
        case ',': k = PY_TOK_COMMA; break;
        case '.': k = PY_TOK_DOT; break;
        case '+': k = PY_TOK_PLUS; break;
        case '-': k = PY_TOK_MINUS; break;
        case '*': k = PY_TOK_STAR; break;
        case '/': k = PY_TOK_SLASH; break;
        case '%': k = PY_TOK_PERCENT; break;
        case '&': k = PY_TOK_AMP; break;
        case '|': k = PY_TOK_PIPE; break;
        case '^': k = PY_TOK_CARET; break;
        case '~': k = PY_TOK_TILDE; break;
        case '=': k = PY_TOK_EQ; break;
        case '<': k = PY_TOK_LT; break;
        case '>': k = PY_TOK_GT; break;
        case '@': k = PY_TOK_AT; break;
        default:
            cf_micro_diag_error_at(line, col, "python: unexpected character '%c'", *p);
        }
        tv_push(out, (PyToken){.kind = k, .text = p, .len = 1, .line = line, .col = col});
        p++;
    }

    if (out->count > 0 && out->items[out->count - 1].kind != PY_TOK_NEWLINE &&
        out->items[out->count - 1].kind != PY_TOK_DEDENT) {
        tv_push(out, (PyToken){.kind = PY_TOK_NEWLINE, .line = line, .col = 1});
    }
    while (indent_top > 0) {
        indent_top--;
        tv_push(out, (PyToken){.kind = PY_TOK_DEDENT, .line = line, .col = 1});
    }
    tv_push(out, (PyToken){.kind = PY_TOK_EOF, .line = line, .col = 1});
}

void py_tokens_free(PyTokenVec *tv) {
    for (size_t i = 0; i < tv->count; i++) free(tv->items[i].str_val);
    free(tv->items);
    memset(tv, 0, sizeof(*tv));
}
