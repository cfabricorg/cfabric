/* MicroWren lexer.  Included by micro_wren.c after wren_internal.h. */

static bool w_native_diag = false;
static const char *w_native_diag_path = NULL;
static int w_native_diag_errors = 0;

typedef struct { int line, col; char msg[128]; } WLexDiag;
static WLexDiag s_lex_diags[4096];
static int s_lex_ndiag;
static int s_lex_diag_cap_line;

static void w_flush_lex_diags(void) {
    for (int i = 0; i < s_lex_ndiag; i++) {
        if (s_lex_diag_cap_line > 0 && s_lex_diags[i].line > s_lex_diag_cap_line)
            continue;
        fprintf(stderr, "[%s line %d] Error at column %d: %s\n",
                w_native_diag_path ? w_native_diag_path : "wren",
                s_lex_diags[i].line, s_lex_diags[i].col, s_lex_diags[i].msg);
    }
    s_lex_ndiag = 0;
    s_lex_diag_cap_line = 0;
}

static void w_native_lex_error(int line, int col, const char *fmt, ...) {
    char msg[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (s_lex_ndiag < (int)(sizeof(s_lex_diags) / sizeof(s_lex_diags[0]))) {
        s_lex_diags[s_lex_ndiag].line = line;
        s_lex_diags[s_lex_ndiag].col = col;
        snprintf(s_lex_diags[s_lex_ndiag].msg, sizeof(s_lex_diags[s_lex_ndiag].msg),
                 "%s", msg);
        s_lex_ndiag++;
    }
    w_native_diag_errors++;
}

static void w_native_lex_error_cap(int line) {
    s_lex_diag_cap_line = line;
}

static void w_error(int line, int col, const char *fmt, ...) __attribute__((noreturn));

static void w_error(int line, int col, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (w_native_diag) {
        w_flush_lex_diags();
        fprintf(stderr, "[%s line %d] Error at column %d: %s\n",
                w_native_diag_path ? w_native_diag_path : "wren", line, col, msg);
        exit(65);
    }
    cf_die(line, "wren: column %d: %s", col, msg);
}

static void __attribute__((unused)) w_error_collect(int line, int col,
                                                    const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    fprintf(stderr, "[%s line %d] Error at column %d: %s\n",
            w_native_diag_path ? w_native_diag_path : "wren", line, col, msg);
    w_native_diag_errors++;
}

static void w_lex_push(WLexer *l, WToken t) {
    if (l->count == l->cap) {
        int ncap = l->cap ? l->cap * 2 : 64;
        WToken *nt = (WToken *)realloc(l->tokens, (size_t)ncap * sizeof(*nt));
        if (!nt) {
            free(l->tokens);
            cf_die(0, "wren: out of memory");
        }
        l->tokens = nt;
        l->cap = ncap;
    }
    l->tokens[l->count++] = t;
}

static bool w_is_ident_start(unsigned char c) {
    return isalpha(c) || c == '_';
}

static bool w_is_ident_continue(unsigned char c) {
    return isalnum(c) || c == '_';
}

static WTokenKind w_keyword(const char *s, size_t n) {
    static const struct { const char *name; size_t len; WTokenKind kind; } table[] = {
        {"class", 5, T_CLASS}, {"construct", 9, T_CONSTRUCT},
        {"static", 6, T_STATIC}, {"foreign", 7, T_FOREIGN},
        {"var", 3, T_VAR}, {"if", 2, T_IF}, {"else", 4, T_ELSE},
        {"while", 5, T_WHILE}, {"for", 3, T_FOR}, {"in", 2, T_IN},
        {"break", 5, T_BREAK}, {"continue", 8, T_CONTINUE},
        {"return", 6, T_RETURN}, {"true", 4, T_TRUE},
        {"false", 5, T_FALSE}, {"null", 4, T_NULL},
        {"this", 4, T_THIS}, {"is", 2, T_IS}, {"import", 6, T_IMPORT}
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (n == table[i].len && memcmp(s, table[i].name, n) == 0)
            return table[i].kind;
    }
    return T_IDENT;
}

static void w_lex_advance(WLexer *l) {
    if (l->src[l->pos] == '\n') {
        l->line++;
        l->col = 1;
    } else {
        l->col++;
    }
    l->pos++;
}

static int w_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t w_scan_inner_string(const char *src, size_t len, size_t j);

static size_t w_scan_interp_expr(const char *src, size_t len, size_t j) {
    int depth = 1;
    while (j < len) {
        char c = src[j];
        if (c == '"') {
            j = w_scan_inner_string(src, len, j + 1);
            if (j > len) return j;
            continue;
        }
        if (c == '/' && j + 1 < len && src[j + 1] == '/') {
            j += 2;
            while (j < len && src[j] != '\n') j++;
            continue;
        }
        if (c == '/' && j + 1 < len && src[j + 1] == '*') {
            int d = 1;
            j += 2;
            while (j < len && d > 0) {
                if (src[j] == '/' && src[j + 1] == '*') { d++; j += 2; }
                else if (src[j] == '*' && src[j + 1] == '/') { d--; j += 2; }
                else j++;
            }
            if (d) return len + 1;
            continue;
        }
        if (c == '(') depth++;
        else if (c == ')') {
            depth--;
            if (depth == 0) return j + 1;
        }
        j++;
    }
    return len + 1;
}

static size_t w_scan_inner_string(const char *src, size_t len, size_t j) {
    while (j < len) {
        char c = src[j];
        if (c == '\\') { j += 2; continue; }
        if (c == '"') return j + 1;
        if (c == '%' && j + 1 < len && src[j + 1] == '(') {
            j = w_scan_interp_expr(src, len, j + 2);
            if (j > len) return j;
            continue;
        }
        j++;
    }
    return len + 1;
}

static void w_utf8_append(char *out, size_t *o, unsigned cp) {
    if (cp <= 0x7Fu) {
        out[(*o)++] = (char)cp;
    } else if (cp <= 0x7FFu) {
        out[(*o)++] = (char)(0xC0u | (cp >> 6));
        out[(*o)++] = (char)(0x80u | (cp & 0x3Fu));
    } else if (cp <= 0xFFFFu) {
        out[(*o)++] = (char)(0xE0u | (cp >> 12));
        out[(*o)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[(*o)++] = (char)(0x80u | (cp & 0x3Fu));
    } else {
        out[(*o)++] = (char)(0xF0u | (cp >> 18));
        out[(*o)++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[(*o)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[(*o)++] = (char)(0x80u | (cp & 0x3Fu));
    }
}

static unsigned w_parse_hex_escape(const char *s, int n, int line, int col) {
    unsigned cp = 0;
    for (int i = 0; i < n; i++) {
        int d = w_hex_digit(s[i]);
        if (d < 0) w_error(line, col, "invalid unicode escape in string literal");
        cp = (cp << 4) | (unsigned)d;
    }
    return cp;
}

static void w_lex_string(WLexer *l) {
    int line = l->line, col = l->col;
    size_t open_pos = l->pos;
    /* Raw triple-quoted string: no escapes or interpolation. */
    if (open_pos + 2 < l->srclen && l->src[open_pos] == '"' &&
        l->src[open_pos + 1] == '"' && l->src[open_pos + 2] == '"') {
        size_t p = open_pos + 3;
        size_t q = p;
        while (q + 2 < l->srclen &&
               !(l->src[q] == '"' && l->src[q + 1] == '"' && l->src[q + 2] == '"'))
            q++;
        if (q + 2 >= l->srclen)
            w_error(line, col, "unterminated raw string literal");
        size_t content_start = p, content_end = q;
        size_t nl = p;
        while (nl < q && l->src[nl] != '\n') nl++;
        if (nl < q) {
            bool only_ws = true;
            for (size_t t = p; t < nl; t++)
                if (l->src[t] != ' ' && l->src[t] != '\t') only_ws = false;
            if (only_ws) content_start = nl + 1;
        }
        if (content_start < content_end) {
            bool has_nl = false;
            size_t last = 0;
            for (size_t t = content_start; t < content_end; t++)
                if (l->src[t] == '\n') { last = t; has_nl = true; }
            if (has_nl) {
                bool only_ws = true;
                for (size_t t = last + 1; t < content_end; t++)
                    if (l->src[t] != ' ' && l->src[t] != '\t') only_ws = false;
                if (only_ws) content_end = last;
            }
        }
        size_t len = content_end - content_start;
        char *out = (char *)w_alloc(l->arena, len + 1);
        if (len) memcpy(out, l->src + content_start, len);
        out[len] = '\0';
        size_t end = q + 3;
        while (l->pos < end) w_lex_advance(l);
        WToken t;
        memset(&t, 0, sizeof(t));
        t.kind = T_STRING;
        t.text = l->src + content_start;
        t.len = len;
        t.line = line;
        t.col = col;
        t.sval = out;
        t.slen = len;
        w_lex_push(l, t);
        return;
    }

    w_lex_advance(l); /* opening quote */
    size_t start = l->pos;
    size_t j = l->pos;
    int sl = l->line, sc = l->col;
    bool has_interp = false;
    while (j < l->srclen && l->src[j] != '"') {
        char c = l->src[j];
        if (c == '\\') {
            if (j + 1 >= l->srclen) break;
            j += 2;
            continue;
        }
        if (c == '%' && j + 1 < l->srclen && l->src[j + 1] == '(') {
            if (!l->allow_interp)
                w_error(sl, sc, "string interpolation is outside the supported Wren subset");
            has_interp = true;
            j = w_scan_interp_expr(l->src, l->srclen, j + 2);
            if (j > l->srclen) {
                int eofl = 1;
                for (size_t q = 0; q < l->srclen; q++)
                    if (l->src[q] == '\n') eofl++;
                w_error(eofl, 1, "unterminated string interpolation");
            }
            continue;
        }
        j++;
    }
    if (j >= l->srclen || l->src[j] != '"')
        w_error(line, col, "unterminated string literal");
    size_t rawlen = j - start;
    char *out = (char *)w_alloc(l->arena, rawlen + 1);
    size_t o = 0;
    if (has_interp) {
        memcpy(out, l->src + start, rawlen);
        out[rawlen] = '\0';
        o = rawlen;
        goto wren_string_decoded;
    }
    for (size_t i = 0; i < rawlen; i++) {
        char c = l->src[start + i];
        if (c != '\\') {
            out[o++] = c;
            continue;
        }
        if (++i >= rawlen) w_error(line, col, "unterminated escape in string");
        char e = l->src[start + i];
        switch (e) {
            case 'n': out[o++] = '\n'; break;
            case 't': out[o++] = '\t'; break;
            case 'r': out[o++] = '\r'; break;
            case 'b': out[o++] = '\b'; break;
            case 'f': out[o++] = '\f'; break;
            case 'v': out[o++] = '\v'; break;
            case '0': out[o++] = '\0'; break;
            case '%': out[o++] = '%'; break;
            case '"': out[o++] = '"'; break;
            case '\\': out[o++] = '\\'; break;
            case 'x': {
                if (i + 2 >= rawlen)
                    w_error(line, col, "invalid \\x escape in string literal");
                int a = w_hex_digit(l->src[start + i + 1]);
                int b = w_hex_digit(l->src[start + i + 2]);
                if (a < 0 || b < 0)
                    w_error(line, col, "invalid \\x escape in string literal");
                out[o++] = (char)((a << 4) | b);
                i += 2;
                break;
            }
            case 'u': {
                if (i + 4 >= rawlen)
                    w_error(line, col, "invalid \\u escape in string literal");
                unsigned cp = w_parse_hex_escape(l->src + start + i + 1, 4, line, col);
                w_utf8_append(out, &o, cp);
                i += 4;
                break;
            }
            case 'U': {
                if (i + 8 >= rawlen)
                    w_error(line, col, "invalid \\U escape in string literal");
                unsigned cp = w_parse_hex_escape(l->src + start + i + 1, 8, line, col);
                w_utf8_append(out, &o, cp);
                i += 8;
                break;
            }
            default:
                w_error(line, col, "unsupported string escape '\\%c'", e);
        }
    }
    out[o] = '\0';
wren_string_decoded:;
    size_t end = j + 1;
    while (l->pos < end) w_lex_advance(l);
    WToken t;
    memset(&t, 0, sizeof(t));
    t.kind = T_STRING;
    t.text = l->src + start;
    t.len = rawlen;
    t.line = line;
    t.col = col;
    t.sval = out;
    t.slen = o;
    w_lex_push(l, t);
}

static void w_lex_number(WLexer *l) {
    int line = l->line, col = l->col;
    size_t start = l->pos;
    bool is_float = false;
    bool is_hex = false;
    unsigned long long iv = 0;
    if (l->src[l->pos] == '0' && (l->src[l->pos + 1] == 'x' || l->src[l->pos + 1] == 'X')) {
        is_hex = true;
        l->pos += 2; l->col += 2;
        if (w_hex_digit(l->src[l->pos]) < 0) w_error(line, col, "invalid hex literal");
        bool overflow = false;
        while (w_hex_digit(l->src[l->pos]) >= 0) {
            unsigned d = (unsigned)w_hex_digit(l->src[l->pos]);
            if (iv > (9223372036854775807ULL - (unsigned long long)d) / 16ULL)
                overflow = true;
            else
                iv = iv * 16u + d;
            l->pos++; l->col++;
        }
        if (overflow) w_error(line, col, "Number literal was too large");
        if (w_is_ident_continue((unsigned char)l->src[l->pos])) {
            if (w_native_diag)
                w_native_lex_error(line, col, "invalid suffix on numeric literal");
            else
                w_error(line, col, "invalid suffix on numeric literal");
        }
    } else {
        while (isdigit((unsigned char)l->src[l->pos]) || l->src[l->pos] == '_') {
            if (isdigit((unsigned char)l->src[l->pos]))
                iv = iv * 10u + (unsigned)(l->src[l->pos] - '0');
            l->pos++; l->col++;
        }
        if (l->src[l->pos] == '.' && l->src[l->pos + 1] != '.' &&
            isdigit((unsigned char)l->src[l->pos + 1])) {
            is_float = true;
            l->pos++; l->col++;
            while (isdigit((unsigned char)l->src[l->pos]) || l->src[l->pos] == '_') {
                l->pos++; l->col++;
            }
        }
        if (l->src[l->pos] == 'e' || l->src[l->pos] == 'E') {
            is_float = true;
            l->pos++; l->col++;
            if (l->src[l->pos] == '+' || l->src[l->pos] == '-') {
                l->pos++; l->col++;
            }
            if (!isdigit((unsigned char)l->src[l->pos]))
                w_error(line, col, "missing exponent in numeric literal");
            while (isdigit((unsigned char)l->src[l->pos])) { l->pos++; l->col++; }
        }
        if (w_is_ident_continue((unsigned char)l->src[l->pos])) {
            if (w_native_diag)
                w_native_lex_error(line, col, "invalid suffix on numeric literal");
            else
                w_error(line, col, "invalid suffix on numeric literal");
        }
    }
    WToken t;
    memset(&t, 0, sizeof(t));
    t.kind = is_float ? T_FLOAT : T_INT;
    t.text = l->src + start;
    t.len = l->pos - start;
    t.line = line;
    t.col = col;
    if (!is_hex) {
        char *tmp = (char *)malloc(t.len + 1);
        if (!tmp) cf_die(0, "wren: out of memory");
        size_t tl = 0;
        for (size_t i = 0; i < t.len; i++)
            if (t.text[i] != '_') tmp[tl++] = t.text[i];
        tmp[tl] = '\0';
        char *endp = NULL;
        double dv = strtod(tmp, &endp);
        if (!endp || *endp) {
            free(tmp);
            w_error(line, col, is_float ? "invalid floating-point literal"
                                        : "invalid numeric literal");
        }
        bool too_large = !(dv >= -1.7976931348623157e308 &&
                           dv <= 1.7976931348623157e308);
        if (is_float) t.fval = dv;
        free(tmp);
        if (too_large) w_error(line, col, "Number literal was too large");
    }
    if (!is_float) t.ival = (long long)iv;
    w_lex_push(l, t);
}

static void w_lex_ident(WLexer *l) {
    int line = l->line, col = l->col;
    size_t start = l->pos;
    while (w_is_ident_continue((unsigned char)l->src[l->pos])) {
        l->pos++; l->col++;
    }
    WToken t;
    memset(&t, 0, sizeof(t));
    t.text = l->src + start;
    t.len = l->pos - start;
    t.line = line;
    t.col = col;
    t.kind = w_keyword(t.text, t.len);
    w_lex_push(l, t);
}

static void w_lex_punct(WLexer *l, WTokenKind kind, size_t n) {
    WToken t;
    memset(&t, 0, sizeof(t));
    t.kind = kind;
    t.text = l->src + l->pos;
    t.len = n;
    t.line = l->line;
    t.col = l->col;
    for (size_t i = 0; i < n; i++) w_lex_advance(l);
    w_lex_push(l, t);
}

static void w_lex(const char *src, WArena *arena, WToken **out_tokens, int *out_count, bool allow_interp, bool emit_lines) {
    if (w_native_diag) { s_lex_ndiag = 0; s_lex_diag_cap_line = 0; }
    WLexer l;
    memset(&l, 0, sizeof(l));
    l.arena = arena;
    l.src = src;
    l.srclen = strlen(src);
    l.allow_interp = allow_interp;
    l.pos = 0;
    l.line = 1;
    l.col = 1;
    if (l.srclen >= 3 && (unsigned char)src[0] == 0xEF &&
        (unsigned char)src[1] == 0xBB && (unsigned char)src[2] == 0xBF) {
        l.pos = 3;
    }
    for (;;) {
        char c = l.src[l.pos];
        if (c == '\0') break;
        if (c == '\n' && emit_lines) {
            /* Line tokens are reported on the line containing the newline,
             * before w_lex_advance increments the line counter. */
            w_lex_punct(&l, T_LINE, 1);
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            w_lex_advance(&l);
            continue;
        }
        if (c == '/' && l.src[l.pos + 1] == '/') {
            while (l.src[l.pos] && l.src[l.pos] != '\n') w_lex_advance(&l);
            continue;
        }
        if (c == '/' && l.src[l.pos + 1] == '*') {
            int line = l.line, col = l.col;
            int depth = 1;
            w_lex_advance(&l);
            w_lex_advance(&l);
            while (depth > 0 && l.src[l.pos]) {
                if (l.src[l.pos] == '/' && l.src[l.pos + 1] == '*') {
                    depth++;
                    w_lex_advance(&l);
                    w_lex_advance(&l);
                } else if (l.src[l.pos] == '*' && l.src[l.pos + 1] == '/') {
                    depth--;
                    w_lex_advance(&l);
                    w_lex_advance(&l);
                } else {
                    w_lex_advance(&l);
                }
            }
            if (depth != 0) w_error(l.line, l.col, "unterminated block comment");
            continue;
        }
        if (c == '"') {
            w_lex_string(&l);
            continue;
        }
        if (isdigit((unsigned char)c)) {
            w_lex_number(&l);
            continue;
        }
        if (w_is_ident_start((unsigned char)c)) {
            w_lex_ident(&l);
            continue;
        }
        switch (c) {
            case '#':
                if (l.line == 1 && l.src[l.pos + 1] == '!' &&
                    l.src[l.pos + 2] == '/') {
                    while (l.src[l.pos] && l.src[l.pos] != '\n') w_lex_advance(&l);
                    continue;
                }
                w_lex_punct(&l, T_HASH, 1);
                continue;
            case '(': w_lex_punct(&l, T_LPAREN, 1); continue;
            case ')': w_lex_punct(&l, T_RPAREN, 1); continue;
            case '{': w_lex_punct(&l, T_LBRACE, 1); continue;
            case '}': w_lex_punct(&l, T_RBRACE, 1); continue;
            case '[': w_lex_punct(&l, T_LBRACKET, 1); continue;
            case ']': w_lex_punct(&l, T_RBRACKET, 1); continue;
            case ',': w_lex_punct(&l, T_COMMA, 1); continue;
            case ':': w_lex_punct(&l, T_COLON, 1); continue;
            case '?': w_lex_punct(&l, T_QUESTION, 1); continue;
            case ';': w_lex_punct(&l, T_SEMI, 1); continue;
            case '~': w_lex_punct(&l, T_TILDE, 1); continue;
            case '^': w_lex_punct(&l, T_CARET, 1); continue;
            case '.':
                if (l.src[l.pos + 1] == '.' && l.src[l.pos + 2] == '.')
                    w_lex_punct(&l, T_DOTDOTDOT, 3);
                else if (l.src[l.pos + 1] == '.')
                    w_lex_punct(&l, T_DOTDOT, 2);
                else
                    w_lex_punct(&l, T_DOT, 1);
                continue;
            case '=':
                if (l.src[l.pos + 1] == '=') w_lex_punct(&l, T_EQ, 2);
                else w_lex_punct(&l, T_ASSIGN, 1);
                continue;
            case '!':
                if (l.src[l.pos + 1] == '=') w_lex_punct(&l, T_NE, 2);
                else w_lex_punct(&l, T_BANG, 1);
                continue;
            case '<':
                if (l.src[l.pos + 1] == '=') w_lex_punct(&l, T_LE, 2);
                else if (l.src[l.pos + 1] == '<') w_lex_punct(&l, T_SHL, 2);
                else w_lex_punct(&l, T_LT, 1);
                continue;
            case '>':
                if (l.src[l.pos + 1] == '=') w_lex_punct(&l, T_GE, 2);
                else if (l.src[l.pos + 1] == '>') w_lex_punct(&l, T_SHR, 2);
                else w_lex_punct(&l, T_GT, 1);
                continue;
            case '+':
                if (l.src[l.pos + 1] == '=') w_lex_punct(&l, T_PLUS_EQ, 2);
                else w_lex_punct(&l, T_PLUS, 1);
                continue;
            case '-':
                if (l.src[l.pos + 1] == '=') w_lex_punct(&l, T_MINUS_EQ, 2);
                else w_lex_punct(&l, T_MINUS, 1);
                continue;
            case '*':
                if (l.src[l.pos + 1] == '=') w_lex_punct(&l, T_STAR_EQ, 2);
                else w_lex_punct(&l, T_STAR, 1);
                continue;
            case '/':
                if (l.src[l.pos + 1] == '=') w_lex_punct(&l, T_SLASH_EQ, 2);
                else w_lex_punct(&l, T_SLASH, 1);
                continue;
            case '%':
                if (l.src[l.pos + 1] == '=') w_lex_punct(&l, T_PERCENT_EQ, 2);
                else w_lex_punct(&l, T_PERCENT, 1);
                continue;
            case '&':
                if (l.src[l.pos + 1] == '&') w_lex_punct(&l, T_ANDAND, 2);
                else w_lex_punct(&l, T_AMP, 1);
                continue;
            case '|':
                if (l.src[l.pos + 1] == '|') w_lex_punct(&l, T_OROR, 2);
                else w_lex_punct(&l, T_PIPE, 1);
                continue;
            default:
                if (w_native_diag) {
                    unsigned char uc = (unsigned char)c;
                    if (uc >= 0x80 || !isprint(uc))
                        w_native_lex_error(l.line, l.col, "Invalid byte 0x%02x.", uc);
                    else
                        w_native_lex_error(l.line, l.col, "Invalid character '%c'.", c);
                    w_lex_advance(&l);
                    continue;
                }
                w_error(l.line, l.col, "unexpected character '%c'", c);
        }
    }
    WToken eof;
    memset(&eof, 0, sizeof(eof));
    eof.kind = T_EOF;
    eof.line = l.line;
    eof.col = l.col;
    eof.text = l.src + l.pos;
    w_lex_push(&l, eof);
    *out_tokens = l.tokens;
    *out_count = l.count;
}
