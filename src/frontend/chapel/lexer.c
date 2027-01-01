#include "internal.h"
#include "cf_str.h"
#include "cfabric_ir.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* One lifetime for all tokens, bindings and tree nodes in a translation unit. */
typedef struct Page {
    struct Page *next;
    size_t used, capacity;
    unsigned char data[];
} Page;

void ch_destroy(Parser *p) {
    while (p->pages) {
        Page *next = p->pages->next;
        free(p->pages);
        p->pages = next;
    }
    free(p->code);
}

void ch_error(Parser *p, Lexeme t, const char *fmt, ...) {
    char message[512];
    va_list ap;
    va_start(ap, fmt);
    size_t off = 0;
    if (p->module) off = snprintf(message, sizeof(message), "%.240s: ", p->module->path);
    vsnprintf(message + off, sizeof(message) - off, fmt, ap);
    va_end(ap);
    ch_destroy(p);
    cf_die(t.line, "chapel: column %d: %s", t.column, message);
}

void *ch_alloc(Parser *p, size_t size) {
    size_t n = (size + 7) & ~(size_t)7;
    Page *page = p->pages;
    if (!page || n > page->capacity - page->used) {
        size_t capacity = n < 16384 ? 16384 : n;
        page = calloc(1, sizeof(Page) + capacity);
        if (!page) ch_error(p, p->token, "out of memory");
        page->capacity = capacity;
        page->next = p->pages;
        p->pages = page;
    }
    void *result = page->data + page->used;
    page->used += n;
    return result;
}

static void step(Parser *p) {
    if (*p->cursor++ == '\n') {
        p->line++;
        p->line_start = p->cursor;
    }
}

static Lexeme position(Parser *p) {
    return (Lexeme){END, "", p->line, (int)(p->cursor - p->line_start) + 1};
}

void ch_scan(Parser *p) {
    for (;;) {
        while (isspace((unsigned char)*p->cursor)) step(p);
        if (CF_CSTR_PREFIX(p->cursor, "//")) {
            while (*p->cursor && *p->cursor != '\n') step(p);
        } else if (CF_CSTR_PREFIX(p->cursor, "/*")) {
            Lexeme start = position(p);
            int level = 1;
            p->cursor += 2;
            while (level) {
                if (!*p->cursor) ch_error(p, start, "unterminated comment");
                if (CF_CSTR_PREFIX(p->cursor, "/*")) { level++; p->cursor += 2; }
                else if (CF_CSTR_PREFIX(p->cursor, "*/")) { level--; p->cursor += 2; }
                else step(p);
            }
        } else break;
    }
    Lexeme t = position(p);
    const char *start = p->cursor;
    unsigned char c = *start;
    if (!c) { p->token = t; return; }
    p->cursor++;
    if (isalpha(c) || c == '_') {
        t.kind = IDENT;
        while (isalnum((unsigned char)*p->cursor) || *p->cursor == '_') p->cursor++;
    } else if (isdigit(c)) {
        t.kind = INTEGER;
        while (isdigit((unsigned char)*p->cursor)) p->cursor++;
        if (*p->cursor == '.' && p->cursor[1] != '.') {
            t.kind = REAL;
            p->cursor++;
            while (isdigit((unsigned char)*p->cursor)) p->cursor++;
        }
        if (*p->cursor == 'e' || *p->cursor == 'E') {
            t.kind = REAL;
            p->cursor++;
            if (*p->cursor == '-' || *p->cursor == '+') p->cursor++;
            if (!isdigit((unsigned char)*p->cursor)) ch_error(p, t, "expected exponent");
            while (isdigit((unsigned char)*p->cursor)) p->cursor++;
        }
    } else if (c == '"') {
        t.kind = STRING_LIT;
        while (*p->cursor != '"') {
            if (!*p->cursor || *p->cursor == '\n')
                ch_error(p, t, "unterminated string literal");
            /* AUDIT[BLACK] CHPL-01 (source): trailing '\' at EOF steps past NUL (OOB read UB) */
            if (*p->cursor == '\\') step(p);
            step(p);
        }
        step(p);
    } else {
        t.kind = PUNCT;
        if (!strchr("@(){}[]?;,:.+-*/%<>=!&|^~#", c))
            ch_error(p, t, "unsupported character '%c'", c);
        if (c == '*' && *p->cursor == '*') p->cursor++;
        else if ((c == '<' || c == '>') && *p->cursor == c) p->cursor++;
        else if (c == '.' && *p->cursor == '.') {
            p->cursor++;
            if (*p->cursor == '<') p->cursor++;
        } else if ((*p->cursor == '=' && strchr("+-*/%<>=!", c)) ||
                   (*p->cursor == c && (c == '&' || c == '|'))) p->cursor++;
    }
    size_t len = p->cursor - start;
    char *text = ch_alloc(p, len + 1);
    memcpy(text, start, len);
    t.text = text;
    p->token = t;
}

/* Nested sources share the parser's arena and visible bindings. */
Scanner ch_switch_source(Parser *p, const char *source) {
    Scanner saved = ch_position(p);
    p->cursor = p->line_start = source;
    p->line = 1;
    ch_scan(p);
    return saved;
}

void ch_restore_source(Parser *p, Scanner saved) {
    p->cursor = saved.cursor;
    p->line_start = saved.line_start;
    p->line = saved.line;
    p->token = saved.token;
}
