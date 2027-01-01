#include "internal.h"
#include "cf_str.h"
#include "diag.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

const char *rs_raw_string_end(const char *p, const char **content, size_t *len) {
    if (*p != 'r') return NULL;
    const char *q = p + 1;
    while (*q == '#') q++;
    if (*q != '"') return NULL;
    size_t hashes = (size_t)(q - p - 1);
    const char *start = ++q;
    while (*q) {
        if (*q++ != '"') continue;
        size_t n = 0;
        while (n < hashes && q[n] == '#') n++;
        if (n != hashes) continue;
        if (content) *content = start;
        if (len) *len = (size_t)(q - 1 - start);
        return q + hashes;
    }
    return NULL;
}

static char lex_peek(const RsLexer *lex) {
    return lex->src[lex->pos];
}

static char lex_peek_at(const RsLexer *lex, size_t off) {
    return lex->src[lex->pos + off];
}

static char lex_advance(RsLexer *lex) {
    char c = lex->src[lex->pos];
    if (c == '\0') return '\0';
    lex->pos++;
    if (c == '\n') {
        lex->line++;
        lex->col = 1;
    } else {
        lex->col++;
    }
    return c;
}

static void lex_skip_ws_and_comments(RsLexer *lex) {
    for (;;) {
        char c = lex_peek(lex);
        /* Skip a UTF-8 BOM (EF BB BF), normally only at file start. */
        if ((unsigned char)c == 0xEF &&
            (unsigned char)lex_peek_at(lex, 1) == 0xBB &&
            (unsigned char)lex_peek_at(lex, 2) == 0xBF) {
            lex_advance(lex);
            lex_advance(lex);
            lex_advance(lex);
            continue;
        }
        if (isspace((unsigned char)c)) {
            lex_advance(lex);
            continue;
        }
        if (c == '/' && lex_peek_at(lex, 1) == '/') {
            while (lex_peek(lex) && lex_peek(lex) != '\n') lex_advance(lex);
            continue;
        }
        if (c == '/' && lex_peek_at(lex, 1) == '*') {
            int start_line = lex->line;
            int start_col = lex->col;
            lex_advance(lex);
            lex_advance(lex);
            int depth = 1;
            while (depth > 0) {
                char ch = lex_peek(lex);
                if (!ch) {
                    cf_micro_diag_error_at(start_line, start_col,
                                           "unterminated block comment");
                }
                if (ch == '/' && lex_peek_at(lex, 1) == '*') {
                    lex_advance(lex);
                    lex_advance(lex);
                    depth++;
                } else if (ch == '*' && lex_peek_at(lex, 1) == '/') {
                    lex_advance(lex);
                    lex_advance(lex);
                    depth--;
                } else {
                    lex_advance(lex);
                }
            }
            continue;
        }
        break;
    }
}

static RsTokKind lex_keyword(const char *s, size_t len) {
    static const struct {
        CfStr kw;
        RsTokKind kind;
    } k_keywords[] = {
        { CF_STR_INIT("fn"),       RS_TOK_FN },
        { CF_STR_INIT("if"),       RS_TOK_IF },
        { CF_STR_INIT("in"),       RS_TOK_IN },
        { CF_STR_INIT("as"),       RS_TOK_AS },
        { CF_STR_INIT("let"),      RS_TOK_LET },
        { CF_STR_INIT("mut"),      RS_TOK_MUT },
        { CF_STR_INIT("for"),      RS_TOK_FOR },
        { CF_STR_INIT("pub"),      RS_TOK_PUB },
        { CF_STR_INIT("mod"),      RS_TOK_MOD },
        { CF_STR_INIT("use"),      RS_TOK_USE },
        { CF_STR_INIT("else"),     RS_TOK_ELSE },
        { CF_STR_INIT("loop"),     RS_TOK_LOOP },
        { CF_STR_INIT("true"),     RS_TOK_TRUE },
        { CF_STR_INIT("enum"),     RS_TOK_ENUM },
        { CF_STR_INIT("impl"),     RS_TOK_IMPL },
        { CF_STR_INIT("while"),    RS_TOK_WHILE },
        { CF_STR_INIT("break"),    RS_TOK_BREAK },
        { CF_STR_INIT("false"),    RS_TOK_FALSE },
        { CF_STR_INIT("match"),    RS_TOK_MATCH },
        { CF_STR_INIT("const"),    RS_TOK_CONST },
        { CF_STR_INIT("trait"),    RS_TOK_TRAIT },
        { CF_STR_INIT("return"),   RS_TOK_RETURN },
        { CF_STR_INIT("struct"),   RS_TOK_STRUCT },
        { CF_STR_INIT("continue"), RS_TOK_CONTINUE },
    };
    if (len < 2 || len > 8) return RS_TOK_ID;
    static uint8_t s_slots[64];
    static bool s_ready = false;
    if (!s_ready) {
        cf_str_index_build(s_slots, sizeof(s_slots) - 1, k_keywords,
                           sizeof(k_keywords[0]),
                           sizeof(k_keywords) / sizeof(k_keywords[0]));
        s_ready = true;
    }
    int idx = cf_str_index_find(s_slots, sizeof(s_slots) - 1, k_keywords,
                                sizeof(k_keywords[0]), cf_str(s, len));
    return idx >= 0 ? k_keywords[idx].kind : RS_TOK_ID;
}

static int digit_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

/* Length of the valid UTF-8 sequence starting at s, or 0 if invalid. */
static size_t lex_utf8_seq_len(const unsigned char *s) {
    unsigned b0 = s[0];
    if (b0 < 0x80) return 1;
    if (b0 >= 0xc2 && b0 <= 0xdf)
        return (s[1] & 0xc0) == 0x80 ? 2 : 0;
    if (b0 >= 0xe0 && b0 <= 0xef) {
        unsigned lo = b0 == 0xe0 ? 0xa0 : 0x80;
        unsigned hi = b0 == 0xed ? 0x9f : 0xbf;
        if (s[1] < lo || s[1] > hi) return 0;
        return (s[2] & 0xc0) == 0x80 ? 3 : 0;
    }
    if (b0 >= 0xf0 && b0 <= 0xf4) {
        unsigned lo = b0 == 0xf0 ? 0x90 : 0x80;
        unsigned hi = b0 == 0xf4 ? 0x8f : 0xbf;
        if (s[1] < lo || s[1] > hi) return 0;
        if ((s[2] & 0xc0) != 0x80 || (s[3] & 0xc0) != 0x80) return 0;
        return 4;
    }
    return 0;
}

static void lex_validate_utf8(const char *src) {
    const unsigned char *s = (const unsigned char *)src;
    size_t i = 0;
    /* Fast ASCII scan: only compute line/col if an invalid byte is hit. */
    while (s[i]) {
        if (s[i] < 0x80) {
            i++;
            continue;
        }
        size_t len = lex_utf8_seq_len(s + i);
        if (len == 0) {
            int line = 1, col = 1;
            for (size_t k = 0; k < i; k++) {
                if (s[k] == '\n') { line++; col = 1; }
                else col++;
            }
            cf_micro_diag_error_at(line, col, "invalid UTF-8 in source file");
            return;
        }
        i += len;
    }
}

void rs_lex_init(RsLexer *lex, const char *src) {
    lex->src = src ? src : "";
    lex->pos = 0;
    lex->line = 1;
    lex->col = 1;
    memset(&lex->cur, 0, sizeof(lex->cur));
    lex_validate_utf8(lex->src);
    /* A leading hashbang (`#!/...`) is not a Rust token; `#![` is an inner
     * attribute and must not be skipped. */
    if (lex->src[0] == '#' && lex->src[1] == '!' && lex->src[2] != '[')
        while (lex_peek(lex) && lex_advance(lex) != '\n') { }
    rs_lex_next(lex);
}

int rs_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

void rs_lex_next(RsLexer *lex) {
    lex_skip_ws_and_comments(lex);

    RsTok tok;
    memset(&tok, 0, sizeof(tok));
    tok.span.line = lex->line;
    tok.span.col = lex->col;
    tok.span.pos = lex->pos;
    tok.text = lex->src + lex->pos;

    char c = lex_peek(lex);
    if (!c) {
        tok.kind = RS_TOK_EOF;
        lex->cur = tok;
        return;
    }

    if (c == '\'' || (c == 'b' && lex_peek_at(lex, 1) == '\'')) {
        bool is_byte = (c == 'b');
        if (!is_byte && (isalpha((unsigned char)lex_peek_at(lex, 1)) || lex_peek_at(lex, 1) == '_') &&
            lex_peek_at(lex, 2) != '\'') {
            lex_advance(lex);
            size_t lstart = lex->pos;
            while (isalnum((unsigned char)lex_peek(lex)) || lex_peek(lex) == '_') lex_advance(lex);
            tok.text = lex->src + lstart;
            tok.text_len = lex->pos - lstart;
            tok.span.len = lex->pos - tok.span.pos;
            tok.kind = RS_TOK_LABEL;
            lex->cur = tok;
            return;
        }
        if (is_byte) lex_advance(lex);
        lex_advance(lex);
        uint64_t ch_val = 0;
        if (lex_peek(lex) == '\\') {
            lex_advance(lex);
            char esc = lex_advance(lex);
            switch (esc) {
            case 'n': ch_val = '\n'; break;
            case 'r': ch_val = '\r'; break;
            case 't': ch_val = '\t'; break;
            case '0': ch_val = 0; break;
            case '\\': ch_val = '\\'; break;
            case '\'': ch_val = '\''; break;
            case 'u': {
                if (is_byte || lex_peek(lex) != '{')
                    cf_micro_diag_error_at(tok.span.line, tok.span.col, "invalid Unicode escape");
                lex_advance(lex);
                unsigned digits = 0;
                while (lex_peek(lex) != '}') {
                    char ch = lex_peek(lex);
                    if (ch == '_' && digits) {
                        lex_advance(lex);
                        continue;
                    }
                    int d = rs_hex_val(ch);
                    if (d < 0 || digits == 6)
                        cf_micro_diag_error_at(tok.span.line, tok.span.col, "invalid Unicode escape");
                    ch_val = ch_val * 16 + (unsigned)d;
                    digits++;
                    lex_advance(lex);
                }
                if (!digits || ch_val > 0x10ffff || (ch_val >= 0xd800 && ch_val <= 0xdfff))
                    cf_micro_diag_error_at(tok.span.line, tok.span.col, "invalid Unicode scalar");
                lex_advance(lex);
                break;
            }
            case 'x': {
                int h1 = rs_hex_val(lex_advance(lex));
                int h2 = rs_hex_val(lex_advance(lex));
                if (h1 < 0 || h2 < 0) {
                    cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                           "invalid hex escape in char literal");
                }
                ch_val = (uint64_t)((h1 << 4) | h2);
                break;
            }
            default: ch_val = (uint64_t)(unsigned char)esc; break;
            }
        } else {
            ch_val = (uint64_t)(unsigned char)lex_advance(lex);
            if (ch_val >= 0x80) {
                if (is_byte || ch_val < 0xc2 || ch_val > 0xf4)
                    cf_micro_diag_error_at(tok.span.line, tok.span.col, "invalid Unicode character literal");
                unsigned extra = ch_val < 0xe0 ? 1 : ch_val < 0xf0 ? 2 : 3;
                ch_val &= 0x3f >> extra;
                for (unsigned i = 0; i < extra; i++) {
                    unsigned char byte = (unsigned char)lex_peek(lex);
                    if ((byte & 0xc0) != 0x80)
                        cf_micro_diag_error_at(tok.span.line, tok.span.col, "invalid Unicode continuation byte");
                    lex_advance(lex);
                    ch_val = (ch_val << 6) | (byte & 0x3f);
                }
                if ((extra == 2 && ch_val < 0x800) || (extra == 3 && ch_val < 0x10000) ||
                    ch_val > 0x10ffff || (ch_val >= 0xd800 && ch_val <= 0xdfff))
                    cf_micro_diag_error_at(tok.span.line, tok.span.col, "invalid Unicode scalar");
            }
        }
        if (lex_peek(lex) != '\'') {
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unterminated char literal");
        }
        lex_advance(lex);
        tok.span.len = lex->pos - tok.span.pos;
        tok.kind = RS_TOK_INT;
        tok.int_val = ch_val;
        tok.suffix_type = is_byte ? RS_TY_U8 : RS_TY_CHAR;
        lex->cur = tok;
        return;
    }

    if (c == 'r' || ((c == 'b' || c == 'c') && lex_peek_at(lex, 1) == 'r')) {
        bool is_byte = (c == 'b');
        bool is_cstr_raw = (c == 'c');
        size_t base = (is_byte || is_cstr_raw) ? 2 : 1;
        size_t hashes = 0;
        while (lex_peek_at(lex, (int)(base + hashes)) == '#') hashes++;
        if (lex_peek_at(lex, (int)(base + hashes)) == '"') {
            for (size_t i = 0; i < base + hashes + 1; i++) lex_advance(lex);
            size_t str_start = lex->pos;
            while (lex_peek(lex)) {
                if (lex_peek(lex) == '"') {
                    size_t found = 1;
                    while (found <= hashes &&
                           lex_peek_at(lex, (int)found) == '#')
                        found++;
                    if (found > hashes) break;
                }
                lex_advance(lex);
            }
            if (lex_peek(lex) != '"') {
                cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                       "unterminated raw string literal");
            }
            tok.text = lex->src + str_start;
            tok.text_len = lex->pos - str_start;
            tok.int_val = tok.text_len;
            lex_advance(lex);
            for (size_t i = 0; i < hashes; i++) lex_advance(lex);
            tok.span.len = lex->pos - tok.span.pos;
            tok.kind = is_byte ? RS_TOK_BSTR : RS_TOK_STR;
            tok.is_raw = true;
            tok.is_cstr = is_cstr_raw;
            lex->cur = tok;
            return;
        }
    }

    if (c == 'c' && lex_peek_at(lex, 1) == '"') {
        lex_advance(lex);
        lex_advance(lex);
        size_t str_start = lex->pos;
        size_t byte_len = 0;
        while (lex_peek(lex) && lex_peek(lex) != '"') {
            if (lex_peek(lex) == '\\' && lex_peek_at(lex, 1)) {
                lex_advance(lex);
                lex_advance(lex);
            } else {
                lex_advance(lex);
            }
            byte_len++;
        }
        if (lex_peek(lex) != '"') {
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unterminated C string literal");
        }
        tok.text = lex->src + str_start;
        tok.text_len = lex->pos - str_start;
        tok.int_val = byte_len;
        lex_advance(lex);
        tok.span.len = lex->pos - tok.span.pos;
        tok.kind = RS_TOK_STR;
        tok.is_cstr = true;
        lex->cur = tok;
        return;
    }

    if (c == 'b' && lex_peek_at(lex, 1) == '"') {
        lex_advance(lex);
        lex_advance(lex);
        size_t str_start = lex->pos;
        size_t byte_len = 0;
        while (lex_peek(lex) && lex_peek(lex) != '"') {
            if (lex_peek(lex) == '\\' && lex_peek_at(lex, 1)) {
                lex_advance(lex);
                lex_advance(lex);
            } else {
                lex_advance(lex);
            }
            byte_len++;
        }
        if (lex_peek(lex) != '"') {
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unterminated byte string literal");
        }
        tok.text = lex->src + str_start;
        tok.text_len = lex->pos - str_start;
        tok.int_val = byte_len;
        lex_advance(lex);
        tok.span.len = lex->pos - tok.span.pos;
        tok.kind = RS_TOK_BSTR;
        lex->cur = tok;
        return;
    }

    if (c == 'r') {
        const char *end = rs_raw_string_end(tok.text, &tok.text, &tok.text_len);
        if (end) {
            while (lex->src + lex->pos < end) lex_advance(lex);
            tok.span.len = lex->pos - tok.span.pos;
            tok.kind = RS_TOK_STR;
            lex->cur = tok;
            return;
        }
    }

    /* Raw identifiers keep the full source span but the name excludes r#. */
    int raw_id = c == 'r' && lex_peek_at(lex, 1) == '#' &&
                 (isalpha((unsigned char)lex_peek_at(lex, 2)) ||
                  lex_peek_at(lex, 2) == '_');
    if (raw_id) {
        lex_advance(lex);
        lex_advance(lex);
        tok.text += 2;
    }
    if (isalpha((unsigned char)c) || c == '_') {
        while (isalnum((unsigned char)lex_peek(lex)) || lex_peek(lex) == '_') {
            lex_advance(lex);
        }
        tok.span.len = lex->pos - tok.span.pos;
        tok.text_len = tok.span.len - (raw_id ? 2 : 0);
        tok.kind = raw_id ? RS_TOK_ID : lex_keyword(tok.text, tok.text_len);
        lex->cur = tok;
        return;
    }

    if (isdigit((unsigned char)c)) {
        int base = 10;
        if (c == '0') {
            char next = lex_peek_at(lex, 1);
            if (next == 'x' || next == 'X') { base = 16; lex_advance(lex); lex_advance(lex); }
            else if (next == 'b' || next == 'B') { base = 2; lex_advance(lex); lex_advance(lex); }
            else if (next == 'o' || next == 'O') { base = 8; lex_advance(lex); lex_advance(lex); }
        }
        bool is_float = false;
        uint64_t val = 0;
        while (lex_peek(lex)) {
            char ch = lex_peek(lex);
            if (ch == '_') { lex_advance(lex); continue; }
            int d = digit_val(ch);
            if (d >= 0 && d < base) {
                val = val * (uint64_t)base + (uint64_t)d;
                lex_advance(lex);
            } else {
                break;
            }
        }
        /* A trailing dot belongs to the float unless it starts a range
         * or introduces a field or method name. */
        unsigned char after_dot = (unsigned char)lex_peek_at(lex, 1);
        if (base == 10 && lex_peek(lex) == '.' && after_dot != '.' &&
            after_dot != '_' && !isalpha(after_dot) && after_dot < 128) {
            is_float = true;
            lex_advance(lex);
            while (isdigit((unsigned char)lex_peek(lex)) || lex_peek(lex) == '_') lex_advance(lex);
        }
        if (base == 10 && (lex_peek(lex) == 'e' || lex_peek(lex) == 'E')) {
            is_float = true;
            lex_advance(lex);
            if (lex_peek(lex) == '+' || lex_peek(lex) == '-') lex_advance(lex);
            while (isdigit((unsigned char)lex_peek(lex)) || lex_peek(lex) == '_') lex_advance(lex);
        }
        size_t num_end = lex->pos;
        if (isalpha((unsigned char)lex_peek(lex))) {
            size_t suf_start = lex->pos;
            while (isalnum((unsigned char)lex_peek(lex)) || lex_peek(lex) == '_') lex_advance(lex);
            RsTypeKind suf = rs_parse_type_name(lex->src + suf_start, lex->pos - suf_start);
            if (suf == RS_TY_INFER) {
                /* An unsupported suffix is still a valid token in a macro or
                 * disabled item. Keep the spelling and never round it to f64. */
                tok.kind = RS_TOK_UNSUPPORTED_NUMBER;
                tok.span.len = lex->pos - tok.span.pos;
                tok.text_len = tok.span.len;
                lex->cur = tok;
                return;
            }
            tok.suffix_type = suf;
            if (suf == RS_TY_F32 || suf == RS_TY_F64) is_float = true;
        }
        tok.text_len = lex->pos - tok.span.pos;
        tok.span.len = tok.text_len;
        if ((tok.suffix_type == RS_TY_F16 || tok.suffix_type == RS_TY_F128) && base == 10) {
            /* Keep the token intact. Avoid rounding through binary64. */
            tok.kind = RS_TOK_FLOAT;
        } else if (is_float) {
            char buf[64];
            size_t j = 0;
            for (size_t i = tok.span.pos; i < num_end && j + 1 < sizeof(buf); i++) {
                if (lex->src[i] != '_') buf[j++] = lex->src[i];
            }
            buf[j] = '\0';
            tok.kind = RS_TOK_FLOAT;
            tok.float_val = strtod(buf, NULL);
        } else {
            tok.kind = RS_TOK_INT;
            tok.int_val = val;
        }
        lex->cur = tok;
        return;
    }

    if (c == '"') {
        lex_advance(lex);
        size_t str_start = lex->pos;
        while (lex_peek(lex) && lex_peek(lex) != '"') {
            if (lex_peek(lex) == '\\' && lex_peek_at(lex, 1)) lex_advance(lex);
            lex_advance(lex);
        }
        if (lex_peek(lex) != '"') {
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unterminated string literal");
        }
        tok.text = lex->src + str_start;
        tok.text_len = lex->pos - str_start;
        lex_advance(lex);
        tok.span.len = lex->pos - tok.span.pos;
        tok.kind = RS_TOK_STR;
        lex->cur = tok;
        return;
    }

    lex_advance(lex);
    char n = lex_peek(lex);
    switch (c) {
    case '(': tok.kind = RS_TOK_LPAREN; break;
    case ')': tok.kind = RS_TOK_RPAREN; break;
    case '{': tok.kind = RS_TOK_LBRACE; break;
    case '}': tok.kind = RS_TOK_RBRACE; break;
    case '[': tok.kind = RS_TOK_LBRACKET; break;
    case ']': tok.kind = RS_TOK_RBRACKET; break;
    case ',': tok.kind = RS_TOK_COMMA; break;
    case ':':
        if (n == ':') { lex_advance(lex); tok.kind = RS_TOK_COLONCOLON; }
        else tok.kind = RS_TOK_COLON;
        break;
    case ';': tok.kind = RS_TOK_SEMI; break;
    case '#': tok.kind = RS_TOK_HASH; break;
    case '~': tok.kind = RS_TOK_TILDE; break;
    case '@': tok.kind = RS_TOK_AT; break;
    case '$': tok.kind = RS_TOK_DOLLAR; break;
    case '?': tok.kind = RS_TOK_QUESTION; break;
    case '.':
        if (n == '.') {
            lex_advance(lex);
            if (lex_peek(lex) == '=') { lex_advance(lex); tok.kind = RS_TOK_DOTDOTEQ; }
            else if (lex_peek(lex) == '.') { lex_advance(lex); tok.kind = RS_TOK_DOTDOTEQ; }
            else tok.kind = RS_TOK_DOTDOT;
        } else {
            tok.kind = RS_TOK_DOT;
        }
        break;
    case '-':
        if (n == '>') { lex_advance(lex); tok.kind = RS_TOK_ARROW; }
        else if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_MINUSEQ; }
        else tok.kind = RS_TOK_MINUS;
        break;
    case '+':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_PLUSEQ; }
        else tok.kind = RS_TOK_PLUS;
        break;
    case '*':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_STAREQ; }
        else tok.kind = RS_TOK_STAR;
        break;
    case '/':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_SLASHEQ; }
        else tok.kind = RS_TOK_SLASH;
        break;
    case '%':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_PERCENTEQ; }
        else tok.kind = RS_TOK_PERCENT;
        break;
    case '=':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_EQEQ; }
        else if (n == '>') { lex_advance(lex); tok.kind = RS_TOK_FATARROW; }
        else tok.kind = RS_TOK_EQ;
        break;
    case '!':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_NEQ; }
        else tok.kind = RS_TOK_BANG;
        break;
    case '<':
        if (n == '<') {
            lex_advance(lex);
            if (lex_peek(lex) == '=') { lex_advance(lex); tok.kind = RS_TOK_SHLEQ; }
            else tok.kind = RS_TOK_SHL;
        } else if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_LE; }
        else tok.kind = RS_TOK_LT;
        break;
    case '>':
        if (n == '>') {
            lex_advance(lex);
            if (lex_peek(lex) == '=') { lex_advance(lex); tok.kind = RS_TOK_SHREQ; }
            else tok.kind = RS_TOK_SHR;
        } else if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_GE; }
        else tok.kind = RS_TOK_GT;
        break;
    case '&':
        if (n == '&') { lex_advance(lex); tok.kind = RS_TOK_ANDAND; }
        else if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_AMPEQ; }
        else tok.kind = RS_TOK_AMP;
        break;
    case '|':
        if (n == '|') { lex_advance(lex); tok.kind = RS_TOK_OROR; }
        else if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_PIPEEQ; }
        else tok.kind = RS_TOK_PIPE;
        break;
    case '^':
        if (n == '=') { lex_advance(lex); tok.kind = RS_TOK_CARETEQ; }
        else tok.kind = RS_TOK_CARET;
        break;
    default:
        cf_micro_diag_error_at(tok.span.line, tok.span.col,
                               "unexpected character '%c'", c);
    }

    tok.text_len = lex->pos - tok.span.pos;
    tok.span.len = tok.text_len;
    lex->cur = tok;
}

const char *rs_tok_name(RsTokKind kind) {
    switch (kind) {
    case RS_TOK_EOF: return "end of file";
    case RS_TOK_ID: return "identifier";
    case RS_TOK_INT: return "integer";
    case RS_TOK_FLOAT: return "float";
    case RS_TOK_UNSUPPORTED_NUMBER: return "unsupported numeric literal";
    case RS_TOK_STR: return "string";
    case RS_TOK_BSTR: return "byte string";
    case RS_TOK_FN: return "'fn'";
    case RS_TOK_LET: return "'let'";
    case RS_TOK_MUT: return "'mut'";
    case RS_TOK_IF: return "'if'";
    case RS_TOK_ELSE: return "'else'";
    case RS_TOK_WHILE: return "'while'";
    case RS_TOK_FOR: return "'for'";
    case RS_TOK_IN: return "'in'";
    case RS_TOK_LOOP: return "'loop'";
    case RS_TOK_BREAK: return "'break'";
    case RS_TOK_CONTINUE: return "'continue'";
    case RS_TOK_RETURN: return "'return'";
    case RS_TOK_TRUE: return "'true'";
    case RS_TOK_FALSE: return "'false'";
    case RS_TOK_AS: return "'as'";
    case RS_TOK_STRUCT: return "'struct'";
    case RS_TOK_ENUM: return "'enum'";
    case RS_TOK_MATCH: return "'match'";
    case RS_TOK_IMPL: return "'impl'";
    case RS_TOK_CONST: return "'const'";
    case RS_TOK_TRAIT: return "'trait'";
    case RS_TOK_PUB: return "'pub'";
    case RS_TOK_MOD: return "'mod'";
    case RS_TOK_USE: return "'use'";
    case RS_TOK_LPAREN: return "'('";
    case RS_TOK_RPAREN: return "')'";
    case RS_TOK_LBRACE: return "'{'";
    case RS_TOK_RBRACE: return "'}'";
    case RS_TOK_LBRACKET: return "'['";
    case RS_TOK_RBRACKET: return "']'";
    case RS_TOK_COMMA: return "','";
    case RS_TOK_COLON: return "':'";
    case RS_TOK_COLONCOLON: return "'::'";
    case RS_TOK_SEMI: return "';'";
    case RS_TOK_DOT: return "'.'";
    case RS_TOK_ARROW: return "'->'";
    case RS_TOK_FATARROW: return "'=>'";
    case RS_TOK_DOTDOT: return "'..'";
    case RS_TOK_DOTDOTEQ: return "'..='";
    case RS_TOK_AT: return "'@'";
    case RS_TOK_DOLLAR: return "'$'";
    case RS_TOK_HASH: return "'#'";
    case RS_TOK_BANG: return "'!'";
    case RS_TOK_QUESTION: return "'?'";
    case RS_TOK_LABEL: return "label";
    case RS_TOK_EQ: return "'='";
    case RS_TOK_PLUSEQ: return "'+='";
    case RS_TOK_MINUSEQ: return "'-='";
    case RS_TOK_STAREQ: return "'*='";
    case RS_TOK_SLASHEQ: return "'/='";
    case RS_TOK_PERCENTEQ: return "'%='";
    case RS_TOK_AMPEQ: return "'&='";
    case RS_TOK_PIPEEQ: return "'|='";
    case RS_TOK_CARETEQ: return "'^='";
    case RS_TOK_SHLEQ: return "'<<='";
    case RS_TOK_SHREQ: return "'>>='";
    case RS_TOK_EQEQ: return "'=='";
    case RS_TOK_NEQ: return "'!='";
    case RS_TOK_LT: return "'<'";
    case RS_TOK_LE: return "'<='";
    case RS_TOK_GT: return "'>'";
    case RS_TOK_GE: return "'>='";
    case RS_TOK_PLUS: return "'+'";
    case RS_TOK_MINUS: return "'-'";
    case RS_TOK_STAR: return "'*'";
    case RS_TOK_SLASH: return "'/'";
    case RS_TOK_PERCENT: return "'%'";
    case RS_TOK_AMP: return "'&'";
    case RS_TOK_PIPE: return "'|'";
    case RS_TOK_CARET: return "'^'";
    case RS_TOK_SHL: return "'<<'";
    case RS_TOK_SHR: return "'>>'";
    case RS_TOK_ANDAND: return "'&&'";
    case RS_TOK_OROR: return "'||'";
    case RS_TOK_TILDE: return "'~'";
    }
    return "token";
}
