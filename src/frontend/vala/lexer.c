#include "vala.h"
#include "cf_str.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>

void *vala_grow(void *data, size_t *capacity, size_t element, size_t needed) {
    if (needed <= *capacity) return data;
    size_t next = *capacity ? *capacity * 2 : 128;
    if (next < needed) next = needed;
    if (next > INT32_MAX || next > SIZE_MAX / element)
        cf_die(0, "Vala: compiler table too large");
    void *result = realloc(data, next * element);
    if (!result) cf_die(0, "Vala: cannot grow compiler table");
    *capacity = next;
    return result;
}

static bool ident_start(unsigned char c) { return isalpha(c) || c == '_'; }
static bool ident_char(unsigned char c) { return isalnum(c) || c == '_'; }

/* Keep identifier kinds unchanged: these flags describe contextual uses. */
static uint32_t keyword_flags(CfStr word) {
#define KEY(name, flags) {CF_STR_INIT(name), flags}
    static const struct { CfStr name; uint32_t flags; } words[26][5] = {
        ['a' - 'a'] = {KEY("abstract", MOD_ABSTRACT), KEY("async", MOD_ASYNC), KEY("as", V_KW_AS)},
        ['c' - 'a'] = {KEY("class", V_KW_RECORD), KEY("const", V_KW_DECLARATION)},
        ['d' - 'a'] = {KEY("delegate", V_KW_DECLARATION)},
        ['e' - 'a'] = {KEY("extern", MOD_EXTERN), KEY("enum", V_KW_RECORD), KEY("errordomain", V_KW_RECORD)},
        ['i' - 'a'] = {KEY("internal", MOD_INTERNAL), KEY("inline", MOD_INLINE),
                       KEY("interface", V_KW_RECORD), KEY("in", V_KW_IN), KEY("is", V_KW_IS)},
        ['n' - 'a'] = {KEY("namespace", V_KW_DECLARATION), KEY("new", MOD_NEW | V_KW_EXPRESSION)},
        ['o' - 'a'] = {KEY("override", MOD_OVERRIDE)},
        ['p' - 'a'] = {KEY("public", MOD_PUBLIC), KEY("private", MOD_PRIVATE), KEY("protected", MOD_PROTECTED)},
        ['r' - 'a'] = {KEY("return", V_KW_EXPRESSION | V_KW_REGEX_PREFIX)},
        ['s' - 'a'] = {KEY("static", MOD_STATIC), KEY("sealed", MOD_SEALED), KEY("struct", V_KW_RECORD)},
        ['t' - 'a'] = {KEY("throw", V_KW_EXPRESSION)},
        ['u' - 'a'] = {KEY("using", V_KW_DECLARATION), KEY("unowned", V_KW_UNOWNED)},
        ['v' - 'a'] = {KEY("virtual", MOD_VIRTUAL), KEY("var", V_KW_EXPRESSION)},
        ['y' - 'a'] = {KEY("yield", V_KW_EXPRESSION | V_KW_REGEX_PREFIX)},
    };
#undef KEY
    unsigned letter = (unsigned char)word.ptr[0] - 'a';
    if (letter < sizeof(words) / sizeof(*words))
        for (size_t i = 0; i < sizeof(words[0]) / sizeof(*words[0]) && words[letter][i].name.len; i++)
            if (cf_str_eq(word, words[letter][i].name)) return words[letter][i].flags;
    return 0;
}

static void push_token(VUnit *unit, int kind, const char *text, size_t length, int line) {
    unit->tokens = vala_grow(unit->tokens, &unit->token_capacity,
                             sizeof(*unit->tokens), unit->token_count + 1);
    CfStr span = cf_str(text, length);
    unit->tokens[unit->token_count++] = (VToken){
        .text = span, .kind = kind, .line = line, .source = unit->lex_source,
        .keyword = kind == V_ID ? keyword_flags(span) : 0,
    };
}

static bool regex_context(VToken previous) {
    switch (previous.kind) {
    case V_EOF:
    case '=': case ',': case '(': case '[': case '{': case '?': case ':': case ';':
    case '!': case '~': case '+': case '-': case '*': case '%': case '<': case '>':
    case V_EQ: case V_NE: case V_LE: case V_GE: case V_AND: case V_OR: case V_COALESCE: case V_LAMBDA:
        return true;
    default:
        return (previous.keyword & V_KW_REGEX_PREFIX) != 0;
    }
}

static const char *lex_regex(VUnit *unit, const char *s, int line) {
    const char *pattern = s;
    while (*s && *s != '/' && *s != '\n' && *s != '\r') {
        if (*s++ == '\\' && *s && *s != '\n' && *s != '\r') s++;
    }
    if (*s != '/') cf_die(line, "Vala: unterminated regex literal");
    push_token(unit, V_REGEX, pattern, (size_t)(s - pattern), line);

    /* GRegexCompileFlags values are part of the GLib ABI. */
    static const char modifiers[] = "imsxo";
    static const uint32_t compile_flags[] = {1u << 0, 1u << 1, 1u << 2, 1u << 3, 1u << 13};
    uint32_t flags = 0;
    for (s++; ident_char((unsigned char)*s); s++) {
        const char *modifier = strchr(modifiers, *s);
        if (!modifier) cf_die(line, "Vala: unknown regex modifier '%c'", *s);
        uint32_t flag = compile_flags[modifier - modifiers];
        if (flags & flag) cf_die(line, "Vala: duplicate regex modifier '%c'", *s);
        flags |= flag;
    }
    unit->tokens[unit->token_count - 1].regex_flags = flags;
    return s;
}

static const char *lex_tokens(VUnit *unit, const char *source, int *current_line, unsigned nesting);

static const char *lex_verbatim(VUnit *unit, const char *s, int *line) {
    const char *start = s;
    int start_line = *line;
    while (*s) {
        if (*s != '"') {
            if (*s++ == '\n') (*line)++;
            continue;
        }
        const char *quotes = s;
        while (*s == '"') s++;
        if (s - quotes >= 3) {
            push_token(unit, V_VERBATIM, start, (size_t)(s - start - 3), start_line);
            return s;
        }
    }
    cf_die(start_line, "Vala: unterminated verbatim string");
}

static const char *lex_template(VUnit *unit, const char *s, int *line, unsigned nesting) {
    push_token(unit, V_TEMPLATE, s, 0, *line);
    const char *text = s;
    int start_line = *line;
    while (*s && *s != '"') {
        if (*s == '\\' && s[1]) {
            if (s[1] == '\n') (*line)++;
            s += 2;
        /* AUDIT[RED] VALA-06 (source): lex_template lacks $$ escape; 'é' rejected; strtoull ERANGE */
        } else if (*s == '$' && (s[1] == '(' || ident_start((unsigned char)s[1]))) {
            if (s > text) push_token(unit, V_TEXT, text, (size_t)(s - text), start_line);
            push_token(unit, V_TEMPLATE_VALUE, s++, 0, *line);
            if (*s == '(') {
                s = lex_tokens(unit, s + 1, line, nesting + 1);
            } else {
                const char *name = s++;
                while (ident_char((unsigned char)*s)) s++;
                push_token(unit, V_ID, name, (size_t)(s - name), *line);
            }
            push_token(unit, V_TEMPLATE_BOUNDARY, s, 0, *line);
            text = s;
            start_line = *line;
        } else {
            if (*s++ == '\n') (*line)++;
        }
    }
    if (!*s) cf_die(*line, "Vala: unterminated string template");
    if (s > text) push_token(unit, V_TEXT, text, (size_t)(s - text), start_line);
    push_token(unit, V_TEMPLATE_END, s, 0, *line);
    return s + 1;
}

static int punctuation(const char **cursor, int line) {
    static const struct { char suffix; uint16_t kind; } pairs['|' + 1][3] = {
        ['='] = {{'=', V_EQ}, {'>', V_LAMBDA}}, ['!'] = {{'=', V_NE}},
        ['<'] = {{'<', V_SHL}, {'=', V_LE}}, ['>'] = {{'>', V_SHR}, {'=', V_GE}},
        ['&'] = {{'&', V_AND}, {'=', V_AND_EQ}}, ['|'] = {{'|', V_OR}, {'=', V_OR_EQ}},
        ['?'] = {{'?', V_COALESCE}, {'.', V_NULL_MEMBER}},
        ['+'] = {{'+', V_INC}, {'=', V_ADD_EQ}}, ['-'] = {{'-', V_DEC}, {'=', V_SUB_EQ}, {'>', V_ARROW}},
        ['*'] = {{'=', V_MUL_EQ}}, ['/'] = {{'=', V_DIV_EQ}}, ['%'] = {{'=', V_MOD_EQ}},
        ['^'] = {{'=', V_XOR_EQ}}, ['.'] = {{'.', V_DOTS}},
    };
    unsigned char first = (unsigned char)**cursor;
    const char *next = *cursor + 1;
    if (first < sizeof(pairs) / sizeof(*pairs)) {
        for (size_t i = 0; i < sizeof(pairs[0]) / sizeof(*pairs[0]) && pairs[first][i].kind; i++) {
            if (*next != pairs[first][i].suffix) continue;
            int kind = pairs[first][i].kind;
            if (kind == V_DOTS && next[1] != '.') break;
            next++;
            if (kind == V_DOTS) next++;
            else if ((kind == V_SHL || kind == V_SHR) && *next == '=') {
                kind = kind == V_SHL ? V_SHL_EQ : V_SHR_EQ;
                next++;
            }
            *cursor = next;
            return kind;
        }
    }
    if (!strchr("(){}[];,.?:+-*/%=<>!~&|^", first))
        cf_die(line, "Vala: unexpected character '%c'", first);
    *cursor = next;
    return first;
}

static const char *lex_tokens(VUnit *unit, const char *source, int *current_line, unsigned nesting) {
    if (nesting > 256) cf_die(*current_line, "Vala: string templates are nested too deeply");
    int line = *current_line;
    unsigned parentheses = 0;
    const char *s = source;
    VPreprocessor pp = {.active = true};
    size_t first_token = unit->token_count;
    for (;;) {
        if (*s && isspace((unsigned char)*s)) {
            if (*s++ == '\n') line++;
            continue;
        }
        if (s[0] == '/' && s[1] == '/') {
            while (*s && *s != '\n') s++;
            continue;
        }
        if (s[0] == '/' && s[1] == '*') {
            s += 2;
            while (*s && !(s[0] == '*' && s[1] == '/')) {
                if (*s++ == '\n') line++;
            }
            if (!*s) cf_die(line, "Vala: unterminated block comment");
            s += 2;
            continue;
        }
        if (*s == '#') {
            const char *before = s;
            while (before > source && before[-1] != '\n' && isspace((unsigned char)before[-1])) before--;
            if (before == source || before[-1] == '\n') {
                s = vala_preprocess(&pp, s, line);
                continue;
            }
        }
        if (!pp.active && *s) {
            while (*s && *s != '\n') s++;
            continue;
        }
        if (!*s && pp.depth) cf_die(line, "Vala: missing #endif");
        if (nesting && *s == ')' && !parentheses) {
            *current_line = line;
            return s + 1;
        }
        if (s[0] == '@' && s[1] == '"') {
            s = lex_template(unit, s + 2, &line, nesting);
            continue;
        }
        if (CF_CSTR_PREFIX(s, "\"\"\"")) {
            s = lex_verbatim(unit, s + 3, &line);
            continue;
        }

        if (*s == '/' && (unit->token_count == first_token ||
                         regex_context(unit->tokens[unit->token_count - 1]))) {
            s = lex_regex(unit, s + 1, line);
            continue;
        }

        const char *text = s;
        int token_line = line;
        int kind = V_EOF;
        /* AUDIT[RED] VALA-05 (source): @keyword still receives keyword_flags after stripping '@' */
        if (ident_start((unsigned char)*s) || (*s == '@' && ident_char((unsigned char)s[1]))) {
            if (*s == '@') text = ++s;
            do { s++; } while (ident_char((unsigned char)*s));
            kind = V_ID;
        } else if (isdigit((unsigned char)*s) || (*s == '.' && isdigit((unsigned char)s[1]))) {
            bool real = false;
            if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
                s += 2;
                while (isxdigit((unsigned char)*s)) s++;
            } else {
                while (isdigit((unsigned char)*s)) s++;
                /* AUDIT[RED] VALA-04 (source): lexes 1.to_string() as V_REAL without checking isdigit(s[1]) */
                if (*s == '.') {
                    real = true;
                    s++;
                    while (isdigit((unsigned char)*s)) s++;
                }
                if (*s == 'e' || *s == 'E') {
                    real = true;
                    s++;
                    if (*s == '+' || *s == '-') s++;
                    while (isdigit((unsigned char)*s)) s++;
                }
                if (*s == 'f' || *s == 'F') {
                    real = true;
                    s++;
                }
            }
            if (!real) {
                while (*s && strchr("uUlL", *s)) s++;
            }
            kind = real ? V_REAL : V_INT;
        } else if (*s == '"' || *s == '\'') {
            char delimiter = *s++;
            text = s;
            while (*s && *s != delimiter) {
                if (*s == '\n') line++;
                if (*s++ == '\\' && *s) {
                    if (*s == '\n' || *s == '\r') cf_die(line, "Vala: invalid escape sequence");
                    s++;
                }
            }
            if (*s != delimiter) cf_die(token_line, "Vala: unterminated literal");
            kind = delimiter == '"' ? V_TEXT : V_CHAR;
        } else if (*s) {
            kind = punctuation(&s, line);
        }
        size_t length = (size_t)(s - text);
        if (kind == V_TEXT || kind == V_CHAR) s++;
        if (nesting && kind == '(') parentheses++;
        if (nesting && kind == ')') parentheses--;
        if (nesting && kind == V_EOF) cf_die(line, "Vala: unterminated template expression");
        push_token(unit, kind, text, length, token_line);
        if (kind == V_EOF) return s;
    }
}

static void index_groups(VUnit *unit, uint32_t first) {
    static const int8_t group[V_MEMBERSHIP + 1] = {
        ['('] = 1, [')'] = -1, ['['] = 2, [']'] = -2, ['{'] = 3, ['}'] = -3,
        [V_TEMPLATE] = 4, [V_TEMPLATE_END] = -4,
    };
    uint32_t open[5] = {0}, expression = 0;
    uint32_t eof = (uint32_t)unit->token_count - 1;
    VToken *tokens = unit->tokens;
    /* Same-kind stacks match declaration groups. The mixed stack matches expression depth. */
    for (uint32_t i = first; i < eof; i++) {
        int kind = group[tokens[i].kind];
        if (kind > 0) {
            tokens[i].group_end = open[kind];
            tokens[i].expression_end = expression;
            open[kind] = expression = i + 1;
        } else if (kind < 0) {
            if (open[-kind]) {
                VToken *start = &tokens[open[-kind] - 1];
                open[-kind] = start->group_end;
                start->group_end = i;
            }
            if (expression) {
                VToken *start = &tokens[expression - 1];
                expression = start->expression_end;
                start->expression_end = i;
            }
        }
    }
    for (unsigned kind = 1; kind < sizeof(open) / sizeof(*open); kind++)
        while (open[kind]) {
            VToken *start = &tokens[open[kind] - 1];
            open[kind] = start->group_end;
            start->group_end = eof;
        }
}

void vala_lex(VUnit *unit, const char *source, const char *path) {
    const char *previous = g_cf.diagnostic_file;
    g_cf.diagnostic_file = path;
    int line = 1;
    uint32_t first = (uint32_t)unit->token_count;
    lex_tokens(unit, source, &line, 0);
    index_groups(unit, first);
    unit->lex_source++;
    g_cf.diagnostic_file = previous;
}

void vala_warn(const VUnit *u, uint32_t source, int line, const char *fmt, ...) {
    const char *file = vala_source_path(u, source);
    if (file) fprintf(stderr, "cfabric: %s:%d: warning: Vala: ", file, line);
    else fprintf(stderr, "cfabric: line %d: warning: Vala: ", line);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static int hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool unicode_escape(VToken token, size_t *index, uint32_t *value) {
    size_t i = *index;
    if (i + 1 >= token.text.len || token.text.ptr[i] != '\\' || token.text.ptr[i + 1] != 'u') return false;
    if (token.text.len - i < 6) cf_die(token.line, "Vala: incomplete Unicode escape sequence");
    uint32_t codepoint = 0;
    for (size_t digit = i + 2; digit < i + 6; digit++) {
        int hex = hex_digit(token.text.ptr[digit]);
        if (hex < 0) cf_die(token.line, "Vala: expected four hexadecimal digits in Unicode escape");
        codepoint = codepoint * 16 + (unsigned)hex;
    }
    if (codepoint >= 0xd800 && codepoint <= 0xdfff)
        cf_die(token.line, "Vala: Unicode escape cannot encode a surrogate");
    *index += 6;
    *value = codepoint;
    return true;
}

static unsigned char literal_byte(VToken token, size_t *index) {
    unsigned char c = (unsigned char)token.text.ptr[(*index)++];
    if (c != '\\') return c;
    c = (unsigned char)token.text.ptr[(*index)++];
    switch (c) {
    case 'a': return '\a';
    case 'b': return '\b';
    case 'f': return '\f';
    case 'n': return '\n';
    case 'r': return '\r';
    case 't': return '\t';
    case 'v': return '\v';
    case '\\': case '"': case '\'': case '$': return c;
    case 'x': {
        unsigned value = 0;
        size_t start = *index;
        while (*index < token.text.len) {
            int digit = hex_digit(token.text.ptr[*index]);
            if (digit < 0) break;
            value = value * 16 + (unsigned)digit;
            if (value > UINT8_MAX) cf_die(token.line, "Vala: hex escape sequence out of range");
            (*index)++;
        }
        if (*index == start) cf_die(token.line, "Vala: expected a hexadecimal escape digit");
        return (unsigned char)value;
    }
    case '0':
        c = 0;
        for (int digit = 0; digit < 2 && *index < token.text.len; digit++) {
            unsigned char next = (unsigned char)token.text.ptr[*index];
            if (next < '0' || next > '7') break;
            c = (unsigned char)(c * 8 + next - '0');
            (*index)++;
        }
        return c;
    default: cf_die(token.line, "Vala: unsupported escape sequence \\%c", c);
    }
}

uint32_t vala_string(VToken token) {
    static char *decoded;
    static size_t capacity;
    decoded = vala_grow(decoded, &capacity, 1, token.text.len + 1);
    size_t count = 0;
    if (token.kind == V_VERBATIM || token.kind == V_REGEX) {
        count = token.text.len;
        memcpy(decoded, token.text.ptr, count);
    } else {
        for (size_t i = 0; i < token.text.len;) {
            uint32_t codepoint;
            if (!unicode_escape(token, &i, &codepoint)) {
                decoded[count++] = (char)literal_byte(token, &i);
            } else if (codepoint < 0x80) {
                decoded[count++] = (char)codepoint;
            } else {
                if (codepoint >= 0x800) {
                    decoded[count++] = (char)(0xe0 | (codepoint >> 12));
                    decoded[count++] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
                } else {
                    decoded[count++] = (char)(0xc0 | (codepoint >> 6));
                }
                decoded[count++] = (char)(0x80 | (codepoint & 0x3f));
            }
        }
    }
    decoded[count] = '\0';
    return cf_store_literal(decoded, count + 1);
}

VExpr vala_number(VParser *p, VToken token) {
    const char *limit = token.text.ptr + token.text.len;
    if (token.kind == V_CHAR) {
        size_t i = 0;
        if (!token.text.len) cf_die(token.line, "Vala: empty character literal");
        uint32_t c;
        bool unicode = unicode_escape(token, &i, &c);
        if (!unicode) c = literal_byte(token, &i);
        if (i != token.text.len) cf_die(token.line, "Vala: expected one character");
        return vala_value(((VType){.base = TY_U32, .byte_char = !unicode, .unicode_char = unicode}), vala_int(p, c));
    }
    if (token.kind == V_REAL) {
        char *end;
        double value = strtod(token.text.ptr, &end);
        if (end + 1 == limit && (*end == 'f' || *end == 'F')) {
            float single = (float)value;
            uint32_t bits;
            memcpy(&bits, &single, sizeof(bits));
            return vala_value(VT(TY_F32), vala_node(p, OP_CONST, FLAG_PURE | FLAG_FLOAT | FLAG_F32,
                                                    0, V_NONE, V_NONE, V_NONE, cf_add_const(bits)));
        }
        if (end != limit) cf_die(token.line, "Vala: invalid floating-point literal");
        int64_t bits;
        memcpy(&bits, &value, sizeof(bits));
        return vala_value(VT(TY_F64), vala_node(p, OP_CONST, FLAG_PURE | FLAG_FLOAT,
                                                0, V_NONE, V_NONE, V_NONE, cf_add_const(bits)));
    }
    char *end;
    uint64_t value = strtoull(token.text.ptr, &end, 0);
    bool uns = false, wide = false;
    for (; end < limit; end++) {
        if (*end == 'U' || *end == 'u') uns = true;
        else if (*end == 'L' || *end == 'l') wide = true;
        else cf_die(token.line, "Vala: invalid integer literal");
    }
    wide |= value > (uns ? UINT32_MAX : INT32_MAX);
    VType type = VT(wide ? (uns ? TY_U64 : TY_I64) : (uns ? TY_U32 : TY_I32));
    return vala_value(type, vala_int(p, (int64_t)value));
}
