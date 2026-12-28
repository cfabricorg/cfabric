#include "lexer.h"
#include "cf_str.h"
#include "cfabric_ir.h"
#include "cf_utf8.h"

#include <ctype.h>
#include <limits.h>

/* Keep physical line numbers for diagnostics, newlines and parser lookahead.
 * Logical locations travel with lexer snapshots, including deferred bodies. */
static const char *line_directive(VLexer *p, const char *s) {
    s += strspn(s, " \t");
    int n = 0;
    while (isdigit((unsigned char)*s)) {
        int digit = *s++ - '0';
        if (n > (INT_MAX - digit) / 10) cf_die(p->token.line, "V: #line number too large");
        n = n * 10 + digit;
    }
    if (!n) cf_die(p->token.line, "V: expected a positive #line number");
    p->line_delta = n - p->token.line - 1;
    s += strspn(s, " \t");
    if (*s == '"') {
        const char *start = ++s;
        s += strcspn(s, "\"\r\n");
        if (*s != '"') cf_die(p->token.line, "V: unterminated #line filename");
        p->logical_file = cf_str_between(start, s++);
        s += strspn(s, " \t");
    }
    if (*s && *s != '\r' && *s != '\n' && strncmp(s, "//", 2))
        cf_die(p->token.line, "V: unexpected text after #line");
    return s;
}

static void v_skip_trivia(VLexer *p) {
    for (;;) {
        const char *s = p->next;
        if (isspace((unsigned char)*s)) {
            p->token.line += *s == '\n' || (*s == '\r' && s[1] != '\n');
            p->next++;
        } else if (CF_CSTR_PREFIX(s, "#line") && (s[5] == ' ' || s[5] == '\t')) {
            p->next = line_directive(p, s + 5);
        } else if (s[0] == '/' && s[1] == '/') {
            do { s++; } while (*s && *s != '\n' && *s != '\r');
            p->next = s;
        } else if (s[0] == '/' && s[1] == '*') {
            int start_line = p->token.line;
            size_t depth = 1;
            s += 2;
            while (depth) {
                if (!*s) cf_die(start_line, "V: unterminated block comment");
                if (s[0] == '/' && s[1] == '/' && s[2] == '*' && s[3] == '/') {
                    s += 2;
                } else if (s[0] == '/' && s[1] == '*') {
                    depth++;
                    s += 2;
                } else if (s[0] == '*' && s[1] == '/') {
                    depth--;
                    s += 2;
                } else {
                    p->token.line += *s == '\n' || (*s == '\r' && s[1] != '\n');
                    s++;
                }
            }
            p->next = s;
        } else {
            return;
        }
    }
}

static void scan_token(VLexer *lex, unsigned depth);

static const char *scan_interpolation(const char *start, int *line, unsigned depth) {
    if (depth >= 128) cf_die(*line, "V: string interpolation is nested too deeply");
    VLexer inner = {.next = start, .token.line = *line};
    unsigned braces = 1;
    while (braces) {
        scan_token(&inner, depth + 1);
        if (!inner.token.kind) cf_die(*line, "V: unterminated string interpolation");
        if (inner.token.kind == '{') braces++;
        if (inner.token.kind == '}') braces--;
    }
    *line = inner.token.line;
    return inner.next;
}

static const char *scan_quote(const char *quote, int *line, unsigned depth, bool raw, bool *interpolated) {
    int start_line = *line;
    for (const char *s = quote + 1; *s; s++) {
        if (*s == *quote) return s + 1;
        if (!raw && *s == '\\' && s[1]) {
            s++;
        } else if (interpolated && *s == '$' && s[1] == '{') {
            *interpolated = true;
            s = scan_interpolation(s + 2, line, depth) - 1;
        }
        if (*s == '\n' || (*s == '\r' && s[1] != '\n')) {
            if (*quote == '`') cf_die(start_line, "V: expected a single-line rune literal");
            (*line)++;
        }
    }
    cf_die(start_line, *quote == '`' ? "V: unterminated rune literal" : "V: unterminated string literal");
}

static const char *scan_number(const char *s, int *kind) {
    *kind = V_INTEGER;
    if (*s == '0' && s[1] && strchr("xXoObB", s[1])) {
        s += 2;
    } else {
        while (isdigit((unsigned char)*s) || *s == '_') s++;
        /* A selector ends the integer, but 2.e-3 is still one literal. */
        bool exponent = s[0] == '.' && (s[1] == 'e' || s[1] == 'E') &&
                        (isdigit((unsigned char)s[2]) || s[2] == '+' || s[2] == '-');
        if (s[0] == '.' && s[1] != '.' && (!isalpha((unsigned char)s[1]) || exponent)) {
            *kind = V_FLOAT;
            s++;
            while (isdigit((unsigned char)*s) || *s == '_') s++;
        }
        if (*s == 'e' || *s == 'E') {
            *kind = V_FLOAT;
            s++;
            if (*s == '+' || *s == '-') s++;
        }
    }
    while (v_name_char((unsigned char)*s)) s++;
    return s;
}

static int keyword(CfStr word) {
#define WORD(s, k) if (cf_str_eq(word, CF_STR_LIT(s))) return k
    switch (word.len) {
    case 2:
        WORD("go", V_SPAWN); WORD("fn", V_FN); WORD("is", V_IS); WORD("as", V_AS);
        WORD("if", V_IF); WORD("in", V_IN); WORD("or", V_OR_BLOCK);
        break;
    case 3:
        WORD("pub", V_PUB); WORD("mut", V_MUT); WORD("for", V_FOR);
        break;
    case 4:
        WORD("enum", V_ENUM); WORD("chan", V_CHAN);
        WORD("else", V_ELSE); WORD("goto", V_GOTO); WORD("true", V_TRUE);
        break;
    case 5:
        WORD("union", V_UNION); WORD("const", V_CONST); WORD("match", V_MATCH);
        WORD("break", V_BREAK); WORD("defer", V_DEFER); WORD("spawn", V_SPAWN);
        WORD("false", V_FALSE);
        break;
    case 6:
        WORD("module", V_MODULE); WORD("import", V_IMPORT); WORD("struct", V_STRUCT);
        WORD("return", V_RETURN); WORD("unsafe", V_UNSAFE); WORD("assert", V_ASSERT);
        break;
    case 8:
        WORD("continue", V_CONTINUE);
        break;
    case 9:
        WORD("interface", V_INTERFACE);
        break;
    }
#undef WORD
    return V_NAME;
}

static void scan_token(VLexer *lex, unsigned depth) {
    lex->token.line += lex->trailing_lines;
    lex->trailing_lines = 0;
    int previous_line = lex->token.line;
    const char *before = lex->next;
    v_skip_trivia(lex);
    lex->newline_before = lex->token.line != previous_line;
    const char *start = lex->next, *end = start;
    if (lex->newline_before || !lex->token.kind) {
        const char *line = start;
        while (line > before && line[-1] != '\n' && line[-1] != '\r') line--;
        lex->indent = 0;
        while (line < start && (*line == ' ' || *line == '\t')) {
            lex->indent++;
            line++;
        }
    }
    int kind = (unsigned char)*start;
    if (isdigit((unsigned char)*start) || (*start == '.' && isdigit((unsigned char)start[1]))) {
        end = scan_number(start, &kind);
    } else if (*start == '\'' || *start == '"' || *start == '`' ||
               ((*start == 'c' || *start == 'r') && (start[1] == '\'' || start[1] == '"'))) {
        bool c_string = *start == 'c', raw = *start == 'r';
        const char *quote = start + (c_string || raw);
        kind = *start == '`' ? V_RUNE : (c_string ? V_CSTRING : raw ? V_RAWSTRING : V_STRING);
        bool interpolated = false;
        int end_line = lex->token.line;
        end = scan_quote(quote, &end_line, depth, raw, kind == V_STRING ? &interpolated : NULL);
        if (interpolated) kind = V_INTERPOLATED_STRING;
        lex->trailing_lines = end_line - lex->token.line;
    } else if (v_name_char((unsigned char)*start)) {
        do { end++; } while (v_name_char((unsigned char)*end));
        kind = keyword(cf_str_between(start, end));
    } else if ((*start == '@' || *start == '$') && v_name_char((unsigned char)start[1])) {
        static const struct { CfStr text; int kind; } directives[] = {
            {CF_STR_INIT("@VMOD_FILE"), V_CT_VMOD_FILE}, {CF_STR_INIT("@VMODROOT"), V_CT_VMODROOT},
            {CF_STR_INIT("@VEXEROOT"), V_CT_VEXEROOT}, {CF_STR_INIT("@VEXE"), V_CT_VEXE},
            {CF_STR_INIT("@FN"), V_CT_FN}, {CF_STR_INIT("@METHOD"), V_CT_METHOD},
            {CF_STR_INIT("@MOD"), V_CT_MOD}, {CF_STR_INIT("@OS"), V_CT_OS},
            {CF_STR_INIT("@COLUMN"), V_CT_COLUMN}, {CF_STR_INIT("@PLATFORM"), V_CT_PLATFORM},
            {CF_STR_INIT("@BUILD_DATE"), V_CT_DATE}, {CF_STR_INIT("@BUILD_TIME"), V_CT_TIME},
            {CF_STR_INIT("@BUILD_TIMESTAMP"), V_CT_TIMESTAMP},
            {CF_STR_INIT("@BACKEND"), V_CT_BACKEND}, {CF_STR_INIT("@CCOMPILER"), V_CT_CC},
            {CF_STR_INIT("@FILE_LINE"), V_CT_FILE_LINE}, {CF_STR_INIT("@LOCATION"), V_CT_LOCATION},
            {CF_STR_INIT("@STRUCT"), V_CT_OWNER}, {CF_STR_INIT("$typeof"), V_CT_TYPEOF},
            {CF_STR_INIT("$tmpl"), V_CT_TEMPLATE}, {CF_STR_INIT("$html"), V_CT_HTML}, {CF_STR_INIT("$embed_file"), V_CT_EMBED},
            {CF_STR_INIT("@FILE"), V_CT_FILE}, {CF_STR_INIT("@DIR"), V_CT_DIR}, {CF_STR_INIT("@LINE"), V_CT_LINE},
            {CF_STR_INIT("$if"), V_CT_IF}, {CF_STR_INIT("$else"), V_CT_ELSE},
            {CF_STR_INIT("$for"), V_CT_FOR}, {CF_STR_INIT("$match"), V_CT_MATCH},
            {CF_STR_INIT("$pkgconfig"), V_CT_PKGCONFIG}, {CF_STR_INIT("$d"), V_CT_DEFINE},
            {CF_STR_INIT("$zero"), V_CT_ZERO}, {CF_STR_INIT("$new"), V_CT_NEW},
            {CF_STR_INIT("$comptime"), V_CT_EVAL}, {CF_STR_INIT("$struct"), V_CT_STRUCT},
        };
        end = start + 2;
        while (v_name_char((unsigned char)*end)) end++;
        CfStr text = cf_str_between(start, end);
        for (size_t i = 0; i < sizeof(directives) / sizeof(*directives); i++) {
            if (cf_str_eq(text, directives[i].text)) { kind = directives[i].kind; break; }
        }
        if (*start == '$' && (cf_str_eq(text, CF_STR_LIT("$sizeof")) ||
            cf_str_eq(text, CF_STR_LIT("$isreftype")) || cf_str_eq(text, CF_STR_LIT("$__offsetof")) ||
            cf_str_eq(text, CF_STR_LIT("$dump")))) {
            start++;
            kind = V_NAME;
        }
        /* Escaped identifiers keep the @ as part of their V name. */
        if (kind == '@') {
            if (islower((unsigned char)start[1]) || start[1] == '_') kind = V_NAME;
            else end = start + 1;
        }
    } else if (*start) {
        static const uint16_t equals[256] = {
            [':'] = V_DECLARE, ['='] = V_EQ, ['!'] = V_NE, ['<'] = V_LE, ['>'] = V_GE,
            ['+'] = V_ADD_ASSIGN, ['-'] = V_SUB_ASSIGN, ['*'] = V_MUL_ASSIGN, ['/'] = V_DIV_ASSIGN,
            ['%'] = V_MOD_ASSIGN, ['&'] = V_AND_ASSIGN, ['|'] = V_OR_ASSIGN, ['^'] = V_XOR_ASSIGN,
        };
        static const uint16_t doubled[256] = {
            ['&'] = V_AND, ['|'] = V_OR, ['+'] = V_INC, ['-'] = V_DEC,
            ['<'] = V_SHL, ['>'] = V_SHR, ['.'] = V_RANGE,
        };
        end++;
        if (*start == '*' && *end == '*' && end[1] == '=') {
            kind = V_POWER_ASSIGN;
            end += 2;
        } else if (*end == '=' && equals[kind]) {
            kind = equals[kind];
            end++;
        } else if (*end == *start && doubled[kind]) {
            kind = doubled[kind];
            end++;
            if (kind == V_RANGE && *end == '.') { kind = V_INCLUSIVE; end++; }
            if (kind == V_SHR && *end == '>') { kind = V_USHR; end++; }
            if (*end == '=' && (kind == V_AND || kind == V_OR)) {
                kind = kind == V_AND ? V_LOGICAL_AND_ASSIGN : V_LOGICAL_OR_ASSIGN;
                end++;
            } else if (*end == '=' && kind >= V_SHL && kind <= V_USHR) {
                kind = kind == V_SHL ? V_SHL_ASSIGN : kind == V_SHR ? V_SHR_ASSIGN : V_USHR_ASSIGN;
                end++;
            }
        } else if (*start == '<' && *end == '-') {
            kind = V_ARROW;
            end++;
        } else if (*start == '!' && *end == 'i' && (end[1] == 'n' || end[1] == 's') &&
                   !v_name_char((unsigned char)end[2])) {
            kind = end[1] == 'n' ? V_NOT_IN : V_NOT_IS;
            end += 2;
        }
    } else if (lex->close_script) {
        /* Emit the implicit main's closing brace once, before EOF. */
        kind = '}';
        lex->close_script = false;
    }
    lex->next = end;
    lex->token = (VToken){cf_str_between(start, end), kind, lex->token.line};
}

void v_advance(VLexer *lex) {
    scan_token(lex, 0);
    /* Empty parentheses denote a call or declaration, never a match subject. */
    if (lex->token.kind == V_MATCH) {
        VLexer next = *lex;
        scan_token(&next, 0);
        if (next.token.kind == '(') {
            scan_token(&next, 0);
            if (next.token.kind == ')') lex->token.kind = V_NAME;
        }
    }
}

bool v_skip_group(VLexer *lex, int open) {
    int close = open == '(' ? ')' : open == '[' ? ']' : '}';
    unsigned depth = 1;
    while (depth) {
        v_advance(lex);
        if (!lex->token.kind) return false;
        if (lex->token.kind == open) depth++;
        if (lex->token.kind == close) depth--;
    }
    v_advance(lex);
    return true;
}

static int digit_value(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static unsigned escape_digits(const char **cursor, const char *end, unsigned digits,
                              unsigned base, int line, const char *literal) {
    const char *p = *cursor;
    unsigned value = 0;
    for (unsigned i = 0; i < digits; i++) {
        int digit = p < end ? digit_value(*p++) : -1;
        if (digit < 0 || (unsigned)digit >= base) cf_die(line, "V: invalid %s escape", literal);
        value = value * base + (unsigned)digit;
    }
    *cursor = p;
    return value;
}

static unsigned rune_byte(const char **cursor, const char *end, int line, bool *unicode) {
    const char *p = *cursor;
    if (p == end) cf_die(line, "V: expected a single rune");
    unsigned value = (unsigned char)*p++;
    if (value == '\\') {
        const char *escapes = "abefnrtv\\`'\"$";
        const char *values = "\a\b\033\f\n\r\t\v\\`'\"$";
        char ch = *p++;
        const char *escape = strchr(escapes, ch);
        if (escape) {
            value = (unsigned char)values[escape - escapes];
        } else if (p == end && ch >= '0' && ch <= '7') {
            value = (unsigned)(ch - '0');
        } else {
            bool octal = ch >= '0' && ch <= '7';
            unsigned digits = 0;
            switch (ch) {
            case 'x': digits = 2; break;
            case 'u': digits = 4; break;
            case 'U': digits = 8; break;
            default:
                if (!octal) cf_die(line, "V: unsupported rune escape \\%c", ch);
                digits = 3;
                p--;
                break;
            }
            *unicode = ch == 'u' || ch == 'U';
            value = escape_digits(&p, end, digits, octal ? 8 : 16, line, "rune");
            if (!*unicode && value > 255) cf_die(line, "V: rune byte escape is out of range");
        }
    }
    *cursor = p;
    return value;
}

uint32_t v_rune_value(VToken token) {
    const char *p = token.text.ptr + 1, *end = token.text.ptr + token.text.len - 1;
    bool unicode = false;
    uint32_t code = rune_byte(&p, end, token.line, &unicode);
    // A lone byte escape names its numeric value. Multiple bytes encode UTF-8.
    if (p == end && token.text.ptr[1] == '\\' && !unicode) return code;
    if (!unicode && code >= 0x80) {
        unsigned extra;
        if (code >= 0xc2 && code <= 0xdf) extra = 1;
        else if (code >= 0xe0 && code <= 0xef) extra = 2;
        else if (code >= 0xf0 && code <= 0xf4) extra = 3;
        else cf_die(token.line, "V: invalid UTF-8 in rune literal");
        code &= 0x3f >> extra;
        for (unsigned i = 0; i < extra; i++) {
            unsigned byte = rune_byte(&p, end, token.line, &unicode);
            if (unicode || (byte & 0xc0) != 0x80) cf_die(token.line, "V: invalid UTF-8 in rune literal");
            code = (code << 6) | (byte & 0x3f);
        }
        static const uint32_t minimum[] = {0, 0x80, 0x800, 0x10000};
        if (code < minimum[extra]) cf_die(token.line, "V: invalid UTF-8 in rune literal");
    }
    if (p != end) cf_die(token.line, "V: expected a single rune");
    if (code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff))
        cf_die(token.line, "V: invalid Unicode code point in rune literal");
    return code;
}

static uint32_t store_string_bytes(CfStr text, int line, bool c_string, uint32_t *embedded_size) {
    const char *start = text.ptr, *end = start + text.len;
    /* Reserve space for the literal and its terminating NUL. */
    uint32_t offset = cf_reserve_literal((size_t)(end - start) + 1);
    char *out = g_cf.str_pool + offset;
    bool embedded_nul = false;
    for (const char *s = start; s < end;) {
        char ch = *s++;
        if (ch == '$' && s < end && *s == '{')
            cf_die(line, "V: string interpolation is unsupported here");
        if (ch == '\\') {
            if (s == end) cf_die(line, "V: incomplete string escape");
            switch (ch = *s++) {
            case '\n':
                while (s < end && (*s == ' ' || *s == '\t')) s++;
                continue;
            case 'a': ch = '\a'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'v': ch = '\v'; break;
            case '0': case '1': case '2': case '3':
            case '4': case '5': case '6': case '7':
                if (end - s >= 2 && s[0] >= '0' && s[0] <= '7' && s[1] >= '0' && s[1] <= '7') {
                    s--;
                    unsigned byte = escape_digits(&s, end, 3, 8, line, "octal string");
                    if (byte > 255) cf_die(line, "V: string byte escape is out of range");
                    ch = (char)byte;
                } else if (ch == '0') ch = '\0';
                else *out++ = '\\';
                break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'e':
                if (!c_string) *out++ = '\\';
                else ch = '\x1b';
                break;
            case 'u': case 'U': {
                uint32_t code = escape_digits(&s, end, ch == 'u' ? 4 : 8, 16, line, "Unicode string");
                if (code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff))
                    cf_die(line, "V: invalid Unicode code point in string literal");
                embedded_nul |= code == 0;
                out += cf_utf8_encode(out, code);
                continue;
            }
            case 'x':
                ch = (char)escape_digits(&s, end, 2, 16, line, "hexadecimal string");
                break;
            case '\\': case '\'': case '"': case '$': break;
            default: cf_die(line, "V: unsupported string escape \\%c", ch);
            }
        }
        embedded_nul |= ch == 0;
        *out++ = ch;
    }
    if (embedded_nul && !c_string && !embedded_size)
        cf_die(line, "V: embedded NUL is unsupported in this constant string context");
    if (embedded_size) *embedded_size = embedded_nul ? (uint32_t)(out - g_cf.str_pool) - offset : 0;
    *out = '\0';
    g_cf.str_used = (uint32_t)(out - g_cf.str_pool) + 1;
    return offset;
}

uint32_t v_store_string_text(CfStr text, int line) {
    return store_string_bytes(text, line, false, NULL);
}

uint32_t v_store_string(VToken token) {
    if (token.kind == V_RAWSTRING) {
        CfStr bytes = cf_str(token.text.ptr + 2, token.text.len - 3);
        uint32_t offset = cf_reserve_literal(bytes.len + 1);
        memcpy(g_cf.str_pool + offset, bytes.ptr, bytes.len);
        g_cf.str_pool[offset + bytes.len] = '\0';
        return offset;
    }
    return store_string_bytes(cf_str(token.text.ptr + 1, token.text.len - 2), token.line, token.kind == V_CSTRING, NULL);
}

uint32_t v_store_sized_string(CfStr text, int line, uint32_t *embedded_size) {
    return store_string_bytes(text, line, false, embedded_size);
}
