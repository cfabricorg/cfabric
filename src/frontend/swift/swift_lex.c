#include "swift_internal.h"



/* --- lexer --------------------------------------------------------------- */

int sw_is_id_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}


int sw_is_id(char c) {
    return sw_is_id_start(c) || (c >= '0' && c <= '9');
}



/* Scan a string chunk from inside the literal: l->pos is just past the
 * opening quote or just past the ')' of an interpolation. Stops after the
 * closing quote (interp = 0) or after '\(' (interp = 1), leaving l->pos at the
 * interpolated expression or past the closing quote. */
void sw_lex_string_chunk(SwLexer *l, SwToken *t) {
    int n = 0;
    for (;;) {
        char ch = l->src[l->pos];
        if (!ch || ch == '\n')
            sw_die(l->line, "unterminated string literal");
        if (ch == '"') { l->pos++; break; }
        if (ch == '\\') {
            char e = l->src[l->pos + 1];
            if (!e) sw_die(l->line, "unterminated string literal");
            if (e == '(') { l->pos += 2; t->interp = 1; break; }
            if (e == 'u')
                sw_die(l->line, "'\\u{...}' escapes are not in the S7a subset");
            switch (e) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case '0': ch = '\0'; break;
            case '\\': ch = '\\'; break;
            case '"': ch = '"'; break;
            case '\'': ch = '\''; break;
            default:
                sw_die(l->line, "unknown escape '\\%c' in string literal", e);
            }
            l->pos += 2;
        } else {
            if ((unsigned char)ch > 0x7f)
                sw_die(l->line, "non-ASCII string literals are not in the S7a subset");
            l->pos++;
        }
        if (n == SW_MAX_STRING)
            sw_die(l->line, "string literal exceeds the %d-character limit",
                   SW_MAX_STRING);
        t->text[n++] = ch;
    }
    t->text[n] = 0;
    t->value = n;
    t->line = l->line;
    t->kind = SW_STR;
}



/* Skip one complete string literal whose opening quote is at src[*pos],
 * handling escapes, '\(' interpolations with balanced parentheses and nested
 * string literals. Updates *pos and *line, sets *interp when an interpolation
 * is present, and returns the decoded character count (filling out up to cap
 * characters while no interpolation has been seen). */
int sw_skip_string(const char *src, int *pos, int *line, int *interp,
                          char *out, int cap) {
    int p = *pos;
    int n = 0;
    int decoded = 1;
    if (src[p] != '"') sw_die(*line, "expected a string literal");
    p++;
    for (;;) {
        char ch = src[p];
        if (!ch || ch == '\n')
            sw_die(*line, "unterminated string literal");
        if (ch == '"') { p++; break; }
        if (ch == '\\') {
            char e = src[p + 1];
            if (!e) sw_die(*line, "unterminated string literal");
            if (e == '(') {
                *interp = 1;
                decoded = 0;
                p += 2;
                int depth = 1;
                while (depth > 0) {
                    char c2 = src[p];
                    if (!c2) sw_die(*line, "unterminated string literal");
                    if (c2 == '\n') { (*line)++; p++; continue; }
                    if (c2 == '"') {
                        int nested_interp = 0;
                        (void)sw_skip_string(src, &p, line, &nested_interp, NULL, 0);
                        continue;
                    }
                    if (c2 == '(') depth++;
                    else if (c2 == ')') depth--;
                    p++;
                }
                continue;
            }
            if (e == 'u')
                sw_die(*line, "'\\u{...}' escapes are not in the S7a subset");
            if (decoded) {
                char dch;
                switch (e) {
                case 'n': dch = '\n'; break;
                case 't': dch = '\t'; break;
                case 'r': dch = '\r'; break;
                case '0': dch = '\0'; break;
                case '\\': dch = '\\'; break;
                case '"': dch = '"'; break;
                case '\'': dch = '\''; break;
                default:
                    sw_die(*line, "unknown escape '\\%c' in string literal", e);
                }
                if (out) {
                    if (n == cap)
                        sw_die(*line, "string literal exceeds the %d-character limit", cap);
                    out[n++] = dch;
                }
            }
            p += 2;
            continue;
        }
        if ((unsigned char)ch > 0x7f)
            sw_die(*line, "non-ASCII string literals are not in the S7a subset");
        if (decoded && out) {
            if (n == cap)
                sw_die(*line, "string literal exceeds the %d-character limit", cap);
            out[n++] = ch;
        }
        p++;
    }
    *pos = p;
    return n;
}



void sw_next(SwLexer *l) {
    SwToken *t = &l->t;
    memset(t, 0, sizeof(*t));
    for (;;) {
        while (l->src[l->pos] == ' ' || l->src[l->pos] == '\t' ||
               l->src[l->pos] == '\r' || l->src[l->pos] == '\n') {
            if (l->src[l->pos] == '\n') l->line++;
            l->pos++;
        }
        if (l->src[l->pos] == '/' && l->src[l->pos + 1] == '/') {
            while (l->src[l->pos] && l->src[l->pos] != '\n') l->pos++;
            continue;
        }
        break;
    }
    t->line = l->line;
    char c = l->src[l->pos];
    if (!c) { t->kind = SW_EOF; return; }
    if (sw_is_id_start(c)) {
        int n = 0;
        while (sw_is_id(l->src[l->pos])) {
            if (n < 63) t->text[n++] = l->src[l->pos];
            l->pos++;
        }
        t->text[n] = 0;
        t->kind = SW_ID;
        return;
    }
    if (c >= '0' && c <= '9') {
        long long value = 0;
        int overflow = 0;
        int n = 0;
        while (l->src[l->pos] >= '0' && l->src[l->pos] <= '9') {
            int d = l->src[l->pos] - '0';
            if (value > 922337203685477580LL ||
                (value == 922337203685477580LL && d > 7))
                overflow = 1;
            else
                value = value * 10 + d;
            if (n < 63) t->text[n++] = l->src[l->pos];
            l->pos++;
        }
        if (overflow) sw_die(t->line, "integer literal is too large");
        t->text[n] = 0;
        t->value = value;
        t->kind = SW_INT;
        return;
    }
    if (c == '"') {
        int content_pos = l->pos + 1;
        int interp = 0;
        int n = sw_skip_string(l->src, &l->pos, &l->line, &interp, t->text,
                               SW_MAX_STRING);
        t->text[n] = 0;
        t->value = n;
        t->interp = interp;
        t->raw_pos = content_pos;
        t->kind = SW_STR;
        return;
    }
    static const char *three[] = {"===", "!==", "..<", "...", NULL};
    for (int i = 0; three[i]; i++) {
        if (l->src[l->pos] == three[i][0] && l->src[l->pos + 1] == three[i][1] &&
            l->src[l->pos + 2] == three[i][2]) {
            t->text[0] = three[i][0]; t->text[1] = three[i][1]; t->text[2] = three[i][2]; t->text[3] = 0;
            l->pos += 3;
            t->kind = SW_SYM;
            return;
        }
    }
    static const char *two[] = {"->", "==", "!=", "<=", ">=", "&&", "||", "??",
                                "+=", "-=", "*=", "/=", NULL};
    for (int i = 0; two[i]; i++) {
        if (l->src[l->pos] == two[i][0] && l->src[l->pos + 1] == two[i][1]) {
            t->text[0] = two[i][0]; t->text[1] = two[i][1]; t->text[2] = 0;
            l->pos += 2;
            t->kind = SW_SYM;
            return;
        }
    }
    t->text[0] = c; t->text[1] = 0;
    l->pos++;
    t->kind = SW_SYM;
}

