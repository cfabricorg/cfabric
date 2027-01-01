#include "swift_internal.h"
#include "cf_str.h"
#include "cf_utf8.h"
#include <float.h>



/* --- lexer --------------------------------------------------------------- */

int sw_is_id_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}


int sw_is_id(char c) {
    return sw_is_id_start(c) || (c >= '0' && c <= '9');
}



/* Decode either a raw UTF-8 scalar or a Swift Unicode escape. Both the
 * skipping lexer and interpolation replay must consume the same bytes. */
static void sw_lex_scalar(const char *src, int *pos, int line, int hashes, char *out, int *n, int cap) {
    int i = *pos;
    uint32_t scalar = 0;
    if (src[i] == 92) {
        i += 2 + hashes;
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

static int sw_triple(const char *s) {
    return s[0] == '"' && s[1] == '"' && s[2] == '"';
}

static int sw_hashes_match(const char *s, int hashes) {
    for (int i = 0; i < hashes; i++)
        if (s[i] != '#') return 0;
    return 1;
}

static int sw_closing(const char *src, int pos, int line, int hashes) {
    for (; src[pos]; pos++) {
        if (src[pos] == '\\' && sw_hashes_match(src + pos + 1, hashes) &&
            src[pos + 1 + hashes]) pos += 1 + hashes;
        else if (sw_triple(src + pos) && sw_hashes_match(src + pos + 3, hashes)) return pos;
    }
    sw_die(line, "unterminated multiline string literal");
    return 0;
}

/* The whitespace on the final line is the exact prefix to remove on
 * each nonempty content line. Keep offsets in the original source so
 * interpolations can use the normal expression parser. */
int sw_lex_string_chunk(SwLexer *l, int closing, int hashes, char *out, int *len) {
    const char *s = l->src;
    int cap = SW_MAX_LONG_STRING;
    int indent = closing, n = 0;
    while (indent && (s[indent - 1] == ' ' || s[indent - 1] == '\t')) indent--;
    if (closing && (!indent || s[indent - 1] != '\n'))
        sw_die(l->line, "multiline closing delimiter must begin on a new line");
    int interp = 0;
    for (;;) {
        if (closing && s[l->pos - 1] == '\n') {
            if (l->pos == indent) {
                l->pos = closing + 3 + hashes;
                break;
            }
            if (s[l->pos] != '\n' && s[l->pos] != '\r') {
                if (strncmp(s + l->pos, s + indent, closing - indent))
                    sw_die(l->line, "insufficient indentation in multiline string");
                l->pos += closing - indent;
            }
        }
        char ch = s[l->pos];
        if (!ch || (!closing && ch == '\n'))
            sw_die(l->line, "unterminated string literal");
        if (!closing && ch == '"' && sw_hashes_match(s + l->pos + 1, hashes)) {
            l->pos += 1 + hashes;
            break;
        }
        if (ch == 92 && !sw_hashes_match(s + l->pos + 1, hashes)) {
            l->pos++;
            goto append;
        }
        if ((unsigned char)ch >= 128 || (ch == '\\' && s[l->pos + 1 + hashes] == 'u')) {
            sw_lex_scalar(s, &l->pos, l->line, hashes, out, &n, cap);
            continue;
        }
        if (closing && (ch == '\n' || ch == '\r' || ch == '\\')) {
            int end = l->pos;
            if (ch == '\\') end += 1 + hashes + strspn(s + end + 1 + hashes, " \t");
            if (s[end] == '\r') end++;
            if (s[end] == '\n') {
                l->pos = end + 1;
                l->line++;
                if (ch == '\\' && l->pos == indent)
                    sw_die(l->line, "escaped final newline in multiline string");
                if (ch == '\\' || l->pos == indent) continue;
                ch = '\n';
                goto append;
            }
        }
        if (ch == '\\') {
            char e = s[l->pos + 1 + hashes];
            if (!e) sw_die(l->line, "unterminated string literal");
            l->pos += 2 + hashes;
            if (e == '(') { interp = 1; break; }
            switch (e) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case '0': ch = '\0'; break;
            case '\\': ch = '\\'; break;
            case '"': ch = '"'; break;
            case '\'': ch = '\''; break;
            default: sw_die(l->line, "unknown escape '\\%c' in string literal", e);
            }
        } else {
            l->pos++;
        }
append:
        if (n == cap) sw_die(l->line, "string literal exceeds the %d-byte limit", cap);
        out[n++] = ch;
    }
    out[n] = 0;
    *len = n;
    return interp;
}

/* Nested strings occur only inside interpolations. The outer token is
 * replayed from source in that case, so all levels can share scratch. */
static void sw_scan_literal_inner(SwLexer *l, SwToken *t, char *buf) {
    t->hashes = (int)strspn(l->src + l->pos, "#");
    l->pos += t->hashes;
    if (sw_triple(l->src + l->pos)) {
        l->pos += 3;
        if (l->src[l->pos] == '\r') l->pos++;
        if (l->src[l->pos] != '\n')
            sw_die(l->line, "multiline content must begin on a new line");
        l->pos++;
        l->line++;
        t->closing = sw_closing(l->src, l->pos, t->line, t->hashes);
    } else {
        l->pos++;
    }
    t->raw_pos = l->pos;
    t->kind = SW_STR;
    int len;
    int literal_bytes = 0;
    for (;;) {
        int more = sw_lex_string_chunk(l, t->closing, t->hashes, buf, &len);
        literal_bytes += len;
        if (literal_bytes > SW_MAX_LONG_STRING)
            sw_die(t->line, "literal chunks exceed the %d-byte limit", SW_MAX_LONG_STRING);
        if (!more) break;
        t->interp = 1;
        int depth = 1;
        while (depth) {
            char ch = l->src[l->pos];
            if (!ch) sw_die(l->line, "unterminated string literal");
            if (ch == '"' || (ch == '#' && l->src[l->pos + strspn(l->src + l->pos, "#")] == '"')) {
                SwToken nested = {.line = l->line};
                sw_scan_literal_inner(l, &nested, buf);
                continue;
            }
            if (ch == '\n') l->line++;
            if (ch == '(') depth++;
            if (ch == ')') depth--;
            l->pos++;
        }
    }
    /* The declaration pass visits literals before storage is allocated.
     * Keep small constants inline, replay long ones from raw_pos on use. */
    if (l->string_limit && (t->closing || literal_bytes > SW_MAX_STRING)) {
        int limit = literal_bytes > SW_MEDIUM_STRING ? SW_MAX_LONG_STRING : SW_MEDIUM_STRING;
        if (*l->string_limit < limit) *l->string_limit = limit;
    }
    if (!t->interp && len <= SW_MAX_STRING) memcpy(t->text, buf, len + 1);
    t->value = len;
}

static void sw_scan_literal(SwLexer *l, SwToken *t) {
    char buf[SW_MAX_LONG_STRING + 1];
    sw_scan_literal_inner(l, t, buf);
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
        int arch = !strcmp(l->t.text, "arch");
        int environment = !strcmp(l->t.text, "targetEnvironment");
        int module = !strcmp(l->t.text, "canImport");
        int runtime = !strcmp(l->t.text, "_runtime");
        int feature = !strcmp(l->t.text, "hasFeature") || !strcmp(l->t.text, "hasAttribute");
        int version = !strcmp(l->t.text, "swift") || !strcmp(l->t.text, "compiler");
        value = !strcmp(l->t.text, "true");
        /* Swift compilation conditions test flag presence, not a C macro value. */
        for (uint32_t i = 0; i < g_cf.cli_def_count && !value; i++)
            value = !strcmp(l->t.text, g_cf.cli_defs_name[i]);
        sw_next(l);
        if (version) {
            value = sw_version_condition(l);
        } else if (os || arch || environment || module || feature || runtime) {
            if (!sw_cond_accept(l, "(") || l->t.kind != SW_ID)
                sw_die(l->line, "expected name in compilation condition");
            const char *name = l->t.text;
            if (os)
                value = (!strcmp(name, "macOS") && cf_target_darwin()) ||
                        (!strcmp(name, "Windows") && cf_target_windows()) ||
                        (!strcmp(name, "Linux") && g_cf.target_os == CF_OS_LINUX);
            else if (arch)
                value = (!strcmp(name, "arm64") && g_cf.target_arch == ARCH_ARM64) ||
                        (!strcmp(name, "x86_64") && g_cf.target_arch == ARCH_X64) ||
                        (!strcmp(name, "arm") && g_cf.target_arch == ARCH_ARM32) ||
                        (!strcmp(name, "i386") && g_cf.target_arch == ARCH_X86) ||
                        (!strcmp(name, "riscv64") && g_cf.target_arch == ARCH_RV64) ||
                        (!strcmp(name, "riscv32") && g_cf.target_arch == ARCH_RV32) ||
                        (!strcmp(name, "wasm32") && g_cf.target_arch == ARCH_WASM) ||
                        (!strcmp(name, "s390x") && g_cf.target_arch == ARCH_S390X);
            else if (runtime)
                value = !strcmp(name, "_multithreaded") && !(g_cf.cli_flags & CLI_VERILOG) &&
                        (cf_target_darwin() || cf_target_windows() || g_cf.target_os == CF_OS_LINUX);
            else if (feature)
                value = 0; /* No optional language features advertised. */
            else if (environment)
                value = 0; /* No simulator or Mac Catalyst targets. */
            else
                value = !strcmp(name, "Swift") || (cf_target_darwin() &&
                        (!strcmp(name, "os") || !strcmp(name, "MetalKit") || !strcmp(name, "Metal") || !strcmp(name, "CoreVideo") || !strcmp(name, "QuartzCore") || !strcmp(name, "CoreText") || !strcmp(name, "CoreGraphics") || !strcmp(name, "AppKit") || !strcmp(name, "UniformTypeIdentifiers") ||
                         !strcmp(name, "Foundation") || !strcmp(name, "Darwin") || !strcmp(name, "Dispatch") || !strcmp(name, "Security") ||
                         !strcmp(name, "UserNotifications")));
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

/* AUDIT[RED] SWIFT-12 (source): #if prescanner ignores block comments (fails with unterminated #if) */
void sw_conditions(SwLexer *l, SwSkip *skips, int capacity) {
    if (!strchr(l->src, '#')) return;
    struct { int parent, taken, seen_else, line; } stack[SW_MAX_NESTING];
    int depth = 0, active = 1, line = 1;
    SwSkip *initial = skips;
    l->skips = skips;
    for (const char *s = l->src; *s; line++) {
        const char *end = s + strcspn(s, "\n");
        const char *next = end + (*end == '\n');
        const char *hash = s + strspn(s, " \t\r");
        /* A line inside a multiline literal can look exactly like #if. */
        const char *eol = end - (end > s && end[-1] == '\r');
        if (active && eol - s >= 3 && sw_triple(eol - 3) && strncmp(hash, "//", 2)) {
            const char *opening = eol - 3;
            while (opening > s && opening[-1] == '#') opening--;
            int hashes = (int)(eol - 3 - opening);
            int close = sw_closing(l->src, (int)(next - l->src), line, hashes);
            const char *after = l->src + close + 3 + hashes;
            while (s < after) line += *s++ == '\n';
            s += strcspn(s, "\n");
            if (*s) s++;
            continue;
        }
        const char *word = hash + (*hash == '#');
        int start = *hash == '#' && CF_CSTR_PREFIX(word, "if") && !sw_is_id(word[2]);
        int elif = *hash == '#' && CF_CSTR_PREFIX(word, "elseif") && !sw_is_id(word[6]);
        int otherwise = *hash == '#' && CF_CSTR_PREFIX(word, "else") && !sw_is_id(word[4]);
        int finish = *hash == '#' && CF_CSTR_PREFIX(word, "endif") && !sw_is_id(word[5]);
        if (start || elif || otherwise || finish) {
            if (active) {
                if (l->nskips == capacity) {
                    if (!g_cf.allow_buffer_growth)
                        sw_die(line, "too many conditional branches (use --grow-buffers)");
                    size_t bytes = (size_t)capacity * sizeof(*skips);
                    char *grown = cf_grow_source_buffer((char *)skips, (char *)initial, &bytes);
                    if (!grown) sw_die(line, "cannot grow Swift conditional table");
                    capacity = (int)(bytes / sizeof(*skips));
                    l->skips = skips = (SwSkip *)grown;
                }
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
            SwLexer test = {.src = buf, .line = line, .directive = 1};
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

static int sw_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 16;
}

/* Swift allows repeated and trailing underscores after a first digit.
 * Each fraction and exponent must also start with a digit. */
static void sw_lex_number(SwLexer *l) {
    SwToken *t = &l->t;
    const char *s = l->src;
    int start = l->pos, base = 10;
    if (s[start] == '0') {
        char prefix = s[start + 1];
        if (prefix == 'x') base = 16;
        if (prefix == 'o') base = 8;
        if (prefix == 'b') base = 2;
    }
    if (base != 10) {
        l->pos += 2;
        if (sw_digit(s[l->pos]) >= base)
            sw_die(t->line, "expected a base-%d digit after integer prefix", base);
    }
    int overflow = 0, n = 0;
    uint64_t value = 0;
    while (sw_digit(s[l->pos]) < base || s[l->pos] == '_') {
        char c = s[l->pos++];
        if (c == '_') continue;
        int d = sw_digit(c);
        if (value > (UINT64_MAX - d) / base) overflow = 1;
        else value = value * base + d;
        if (n < 63) t->text[n++] = c;
    }
    /* The dot after an anonymous closure parameter starts a tuple
     * projection ($0.1), not the fractional part of a decimal. */
    int fraction = (!start || s[start - 1] != '$') && s[l->pos] == '.' && sw_digit(s[l->pos + 1]) < 10;
    if (!l->directive && base == 10 && (fraction || s[l->pos] == 'e' || s[l->pos] == 'E')) {
        if (fraction) {
            l->pos++;
            while (sw_digit(s[l->pos]) < 10 || s[l->pos] == '_') l->pos++;
        }
        if (s[l->pos] == 'e' || s[l->pos] == 'E') {
            l->pos++;
            if (s[l->pos] == '+' || s[l->pos] == '-') l->pos++;
            if (sw_digit(s[l->pos]) >= 10) sw_die(t->line, "invalid Double exponent");
            while (sw_digit(s[l->pos]) < 10 || s[l->pos] == '_') l->pos++;
        }
        if (sw_is_id(s[l->pos])) sw_die(t->line, "invalid Double literal");
        char *digits = malloc((size_t)(l->pos - start) + 1);
        if (!digits) sw_die(t->line, "cannot allocate Double literal");
        n = 0;
        for (int i = start; i < l->pos; i++)
            if (s[i] != '_') digits[n++] = s[i];
        digits[n] = 0;
        double number = strtod(digits, NULL);
        free(digits);
        if (number > DBL_MAX) sw_die(t->line, "Double literal out of range");
        memcpy(&t->value, &number, sizeof(number));
        t->kind = SW_DOUBLE;
        return;
    }
    if (sw_is_id(s[l->pos])) sw_die(t->line, "invalid digit in base-%d integer literal", base);
    if (overflow) sw_die(t->line, "integer literal is too large");
    t->text[n] = 0;
    memcpy(&t->value, &value, sizeof(value));
    t->kind = value > INT64_MAX ? SW_UINT : SW_INT;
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
            /* Bodies are revisited out of order. Find the next directive
             * without rescanning all earlier files for every '#'. */
            int i = 0, end = l->nskips;
            while (i < end) {
                int mid = i + (end - i) / 2;
                if (l->skips[mid].start < l->pos) i = mid + 1;
                else end = mid;
            }
            if (i < l->nskips && l->skips[i].start == l->pos) {
                l->pos = l->skips[i].end;
                l->line = l->skips[i].next_line;
                continue;
            }
        }
        if (l->src[l->pos] == '/' && l->src[l->pos + 1] == '*') {
            int depth = 1, start = l->line;
            l->pos += 2;
            while (depth) {
                char ch = l->src[l->pos++];
                if (!ch) sw_die(start, "unterminated block comment");
                if (ch == '\n') l->line++;
                if (ch == '/' && l->src[l->pos] == '*') {
                    depth++;
                    l->pos++;
                } else if (ch == '*' && l->src[l->pos] == '/') {
                    depth--;
                    l->pos++;
                }
            }
            continue;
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
    if (sw_is_id_start(c) || c == '`') {
        int escaped = c == '`';
        if (escaped && !sw_is_id_start(l->src[++l->pos]))
            sw_die(t->line, "expected an identifier after backtick");
        int n = 0;
        while (sw_is_id(l->src[l->pos])) {
            /* AUDIT[RED] SWIFT-13 (source): lexer truncates idents at 63 chars vs SwVar 47 chars */
            if (n < 63) t->text[n++] = l->src[l->pos];
            l->pos++;
        }
        if (escaped) {
            if (l->src[l->pos] != '`') sw_die(t->line, "expected closing backtick");
            l->pos++;
        }
        t->text[n] = 0;
        t->kind = SW_ID;
        if (l->uses_uniqueness && t->text[0] == 'i' && !strcmp(t->text, "isKnownUniquelyReferenced"))
            *l->uses_uniqueness = 1;
        return;
    }
    if (c >= '0' && c <= '9') {
        sw_lex_number(l);
        return;
    }
    if (c == '"' || (c == '#' && l->src[l->pos + strspn(l->src + l->pos, "#")] == '"')) {
        sw_scan_literal(l, t);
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
    static const char *two[] = {"->", "~=", "==", "!=", "<=", ">=", "&&", "||", "??",
                                "+=", "-=", "*=", "/=", "^=", "&*", "&+", "&-", NULL};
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

