#include "swift_internal.h"
#include "cf_utf8.h"



/* --- lexer --------------------------------------------------------------- */

int sw_is_id_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}


int sw_is_id(char c) {
    return sw_is_id_start(c) || (c >= '0' && c <= '9');
}



/* Decode either a raw UTF-8 scalar or a Swift Unicode escape. Both the
 * skipping lexer and interpolation replay must consume the same bytes. */
static void sw_lex_scalar(const char *src, int *pos, int line, char *out, int *n, int cap) {
    int i = *pos;
    uint32_t scalar = 0;
    if (src[i] == 92) {
        i += 2;
        if (src[i++] != '{') sw_die(line, "expected '{' in Unicode escape");
        int digits = 0;
        while (src[i] != '}') {
            unsigned char c = src[i++];
            int d = c >= '0' && c <= '9' ? c - '0' :
                    c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                    c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0 || ++digits > 8) sw_die(line, "invalid Unicode escape");
            scalar = scalar * 16 + d;
        }
        if (!digits) sw_die(line, "empty Unicode escape");
        i++;
    } else {
        unsigned char lead = src[i++];
        if (lead < 0xc2 || lead > 0xf4) sw_die(line, "invalid UTF-8 leading byte");
        int more = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        scalar = lead & (0x3f >> more);
        for (int j = 0; j < more; j++) {
            unsigned char c = src[i++];
            if ((c & 0xc0) != 0x80) sw_die(line, "invalid UTF-8 continuation byte");
            scalar = scalar * 64 + (c & 63);
        }
        if ((more == 2 && scalar < 0x800) || (more == 3 && scalar < 0x10000))
            sw_die(line, "overlong UTF-8 sequence");
    }
    if (scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff))
        sw_die(line, "invalid Unicode scalar");
    if (out) {
        char bytes[4];
        int len = (int)cf_utf8_encode(bytes, scalar);
        if (*n + len > cap) sw_die(line, "string literal exceeds the %d-byte limit", cap);
        memcpy(out + *n, bytes, len);
        *n += len;
    }
    *pos = i;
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
        if ((unsigned char)ch >= 128 || (ch == 92 && l->src[l->pos + 1] == 'u')) {
            sw_lex_scalar(l->src, &l->pos, l->line, t->text, &n, SW_MAX_STRING);
            continue;
        }
        if (ch == '\\') {
            char e = l->src[l->pos + 1];
            if (!e) sw_die(l->line, "unterminated string literal");
            if (e == '(') { l->pos += 2; t->interp = 1; break; }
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
        if ((unsigned char)ch >= 128 || (ch == 92 && src[p + 1] == 'u')) {
            sw_lex_scalar(src, &p, *line, decoded ? out : NULL, &n, cap);
            continue;
        }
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



/* Precompute jumps so all passes and saved body offsets see the same source. */
static int sw_cond_accept(SwLexer *l, const char *text) {
    if (l->t.kind != SW_SYM || strcmp(l->t.text, text)) return 0;
    sw_next(l);
    return 1;
}

/* Only the current language mode is supported, so swift() and compiler()
 * have the same version. Missing components compare as zero. */
static int sw_version_condition(SwLexer *l) {
    static const int current[] = {6, 4, 2};
    if (!sw_cond_accept(l, "(")) sw_die(l->line, "expected '(' before version");
    int less = sw_cond_accept(l, "<");
    if (!less && !sw_cond_accept(l, ">="))
        sw_die(l->line, "expected '<' or '>=' before version");
    int cmp = 0;
    for (unsigned i = 0; ; i++) {
        if (l->t.kind != SW_INT) sw_die(l->line, "expected version number");
        int part = i < sizeof(current) / sizeof(*current) ? current[i] : 0;
        if (!cmp && part != l->t.value) cmp = part < l->t.value ? -1 : 1;
        sw_next(l);
        if (!sw_cond_accept(l, ".")) break;
    }
    if (!sw_cond_accept(l, ")")) sw_die(l->line, "expected ')' after version");
    return less ? cmp < 0 : cmp >= 0;
}

static int sw_condition(SwLexer *l, int depth, int precedence) {
    if (depth >= SW_MAX_NESTING) sw_die(l->line, "conditional expression too deep");
    int value;
    if (sw_cond_accept(l, "!")) {
        value = !sw_condition(l, depth + 1, 3);
    } else if (sw_cond_accept(l, "(")) {
        value = sw_condition(l, depth + 1, 1);
        if (!sw_cond_accept(l, ")")) sw_die(l->line, "expected ')' in condition");
    } else {
        if (l->t.kind != SW_ID) sw_die(l->line, "expected Swift compilation condition");
        int os = !strcmp(l->t.text, "os");
        int module = !strcmp(l->t.text, "canImport");
        int version = !strcmp(l->t.text, "swift") || !strcmp(l->t.text, "compiler");
        value = !strcmp(l->t.text, "true");
        sw_next(l);
        if (version) {
            value = sw_version_condition(l);
        } else if (os || module) {
            if (!sw_cond_accept(l, "(") || l->t.kind != SW_ID)
                sw_die(l->line, "expected name in compilation condition");
            const char *name = l->t.text;
            if (os)
                value = (!strcmp(name, "macOS") && cf_target_darwin()) ||
                        (!strcmp(name, "Windows") && cf_target_windows()) ||
                        (!strcmp(name, "Linux") && g_cf.target_os == CF_OS_LINUX);
            else
                value = !strcmp(name, "Swift") || (cf_target_darwin() &&
                        (!strcmp(name, "Foundation") || !strcmp(name, "Security")));
            sw_next(l);
            if (!sw_cond_accept(l, ")")) sw_die(l->line, "expected ')' after name");
        }
    }
    while (l->t.kind == SW_SYM) {
        int op = !strcmp(l->t.text, "&&") ? 2 : !strcmp(l->t.text, "||") ? 1 : 0;
        if (op < precedence) break;
        sw_next(l);
        int rhs = sw_condition(l, depth + 1, op + 1);
        value = op == 2 ? value && rhs : value || rhs;
    }
    return value;
}

void sw_conditions(SwLexer *l, SwSkip *skips, int capacity) {
    if (!strchr(l->src, '#')) return;
    struct { int parent, taken, seen_else, line; } stack[SW_MAX_NESTING];
    int depth = 0, active = 1, line = 1;
    l->skips = skips;
    for (const char *s = l->src; *s; line++) {
        const char *end = s + strcspn(s, "\n");
        const char *next = end + (*end == '\n');
        const char *hash = s + strspn(s, " \t\r");
        const char *word = hash + (*hash == '#');
        int start = *hash == '#' && !strncmp(word, "if", 2) && !sw_is_id(word[2]);
        int elif = *hash == '#' && !strncmp(word, "elseif", 6) && !sw_is_id(word[6]);
        int otherwise = *hash == '#' && !strncmp(word, "else", 4) && !sw_is_id(word[4]);
        int finish = *hash == '#' && !strncmp(word, "endif", 5) && !sw_is_id(word[5]);
        if (start || elif || otherwise || finish) {
            if (active) {
                if (l->nskips == capacity) sw_die(line, "too many conditional branches");
                skips[l->nskips++].start = (int)(hash - l->src);
            }
            if (start) {
                if (depth == SW_MAX_NESTING) sw_die(line, "too many nested #if directives");
                stack[depth].parent = active;
                stack[depth].line = line;
                stack[depth].taken = stack[depth].seen_else = 0;
                depth++;
            } else if (!depth || (!finish && stack[depth - 1].seen_else)) {
                sw_die(line, "unexpected conditional directive");
            }
            int i = depth - 1;
            const char *expr = word + (start ? 2 : elif ? 6 : otherwise ? 4 : 5);
            char buf[512];
            size_t len = (size_t)(end - expr);
            if (len >= sizeof(buf)) sw_die(line, "conditional directive too long");
            memcpy(buf, expr, len);
            buf[len] = 0;
            SwLexer test = {.src = buf, .line = line};
            sw_next(&test);
            if (finish) {
                active = stack[i].parent;
                depth--;
            } else if (otherwise) {
                stack[i].seen_else = 1;
                active = stack[i].parent && !stack[i].taken;
            } else if (stack[i].parent && !stack[i].taken) {
                active = sw_condition(&test, 0, 1);
                stack[i].taken = active;
            } else {
                active = 0;
                s = next;
                continue;
            }
            if (test.t.kind != SW_EOF) sw_die(line, "unexpected text in conditional directive");
            if (active) {
                skips[l->nskips - 1].end = (int)(next - l->src);
                skips[l->nskips - 1].next_line = line + 1;
            }
        }
        s = next;
    }
    if (depth) sw_die(stack[depth - 1].line, "unterminated #if");
}

/* Keep grouping, quotes and escapes opaque to the declaration pass too.
 * The extended delimiter allows unescaped slashes in paths. */
static void sw_lex_regex(SwLexer *l, int extended) {
    SwToken *t = &l->t;
    l->pos += 1 + extended;
    t->kind = SW_REGEX;
    t->raw_pos = l->pos;
    for (;;) {
        unsigned char c = l->src[l->pos];
        if (!c || c == '\n' || c == '\r') sw_die(l->line, "unterminated regex literal");
        if (c >= 128) sw_die(l->line, "regex literals require ASCII");
        if (c == '/' && (!extended || l->src[l->pos + 1] == '#')) {
            t->value = l->pos - t->raw_pos;
            l->pos += 1 + extended;
            return;
        }
        l->pos++;
        if (c == '\\') {
            unsigned char next = l->src[l->pos];
            if (!next || next == '\n' || next == '\r') sw_die(l->line, "unterminated regex literal");
            if (next >= 128) sw_die(l->line, "regex literals require ASCII");
            l->pos++;
        }
    }
}

void sw_next(SwLexer *l) {
    SwToken *t = &l->t;
    int operand = t->kind == SW_SYM && t->text[1] == 0 && strchr("(=,:", t->text[0]);
    memset(t, 0, sizeof(*t));
    for (;;) {
        while (l->src[l->pos] == ' ' || l->src[l->pos] == '\t' ||
               l->src[l->pos] == '\r' || l->src[l->pos] == '\n') {
            if (l->src[l->pos] == '\n') l->line++;
            l->pos++;
        }
        if (l->src[l->pos] == '#') {
            int i = 0;
            while (i < l->nskips && l->skips[i].start != l->pos) i++;
            if (i < l->nskips) {
                l->pos = l->skips[i].end;
                l->line = l->skips[i].next_line;
                continue;
            }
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
    if ((c == '/' && operand) || (c == '#' && l->src[l->pos + 1] == '/')) {
        sw_lex_regex(l, c == '#');
        return;
    }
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
    static const char *three[] = {"===", "!==", "..<", "...", "&+=", "&-=", "&*=", NULL};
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

