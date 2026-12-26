#include "fmt.h"
#include "graph.h"
#include <ctype.h>
#include <string.h>

/* Shared lexical layout for the non-C frontends. Preserve line boundaries:
 * indentation, automatic semicolons and fixed source columns are significant
 * in different languages. Only opt into rules shared by a syntax family. */
static int among(const char *lang, const char *names) {
    size_t n = strlen(lang);
    for (const char *p = names; *p; ) {
        size_t k = strcspn(p, " ");
        if (n == k && !memcmp(lang, p, k)) return 1;
        p += k + (p[k] != 0);
    }
    return 0;
}

FmtLayout fmt_layout(const char *lang, int compact, int idiomatic) {
    FmtLayout l = {.trim = 1, .indent = -1};
    if (among(lang, "fab python micropython ruby micronim microjulia micromojo micror cfperl"))
        l.comment = "#";
    else if (among(lang, "lua microlua microada")) l.comment = "--";
    else if (among(lang, "microbasic")) l.comment = "'";
    else if (among(lang, "microfortran")) l.comment = "!";
    else if (among(lang, "micromatlab")) l.comment = "%";
    else if (among(lang, "lisp asm")) l.comment = ";";
    else if (among(lang, "tforth microforth")) l.comment = "\\";
    else if (among(lang, "dynamo")) l.comment = "*";
    else {
        l.comment = "//";
        l.block_comments = 1;
        l.braces = strcmp(lang, "micropascal") != 0;
    }
    l.commas = !among(lang, "lisp asm tforth microforth dynamo cfperl ruby micropascal");
    l.assignment = l.commas && !among(lang, "microfortran micromatlab microada");
    if (among(lang, "rust swift microjava microcsharp v microgo vala microzig")) {
        l.indent = among(lang, "v microgo") ? 0 : 4;
    }
    if (idiomatic) {
        if (among(lang, "microgo v")) l.indent = 0;
        else if (among(lang, "microjs ts ruby lua microlua")) l.indent = 2;
        else l.indent = 4;
    }
    if (compact) l.commas = l.assignment = 0;
    return l;
}

static const char *quoted(const char *p, const char *lang, unsigned depth);

/* Preserve the entire expression, including nested strings. A slash could
 * begin a regex, so leave the rest untouched when we cannot find a safe end. */
static const char *interpolation(const char *p, const char *lang, unsigned depth) {
    char open = *p++, close = open == '(' ? ')' : '}';
    size_t levels = 1;
    while (*p) {
        if (*p == '/') return p + strlen(p);
        if (strchr("\"'`", *p)) {
            p = quoted(p, lang, depth + 1);
            continue;
        }
        if (*p == open) levels++;
        if (*p == close && !--levels) return p + 1;
        p++;
    }
    return p;
}

static const char *quoted(const char *p, const char *lang, unsigned depth) {
    if (depth >= 32) return p + strlen(p);
    char quote = *p;
    int swift = quote == '"' && !strcmp(lang, "swift");
    int template = (quote == '`' && among(lang, "microjs ts")) || !strcmp(lang, "v");
    int width = p[1] == quote && p[2] == quote ? 3 : 1;
    p += width;
    while (*p) {
        if (*p == quote && (width == 1 || (p[1] == quote && p[2] == quote))) return p + width;
        if ((template && *p == '$' && p[1] == '{') || (swift && *p == '\\' && p[1] == '(')) {
            p = interpolation(p + 1, lang, depth);
            continue;
        }
        if (*p == '\\' && p[1]) p++;
        p++;
    }
    return p;
}

static int horizontal(char c) { return c == ' ' || c == '\t'; }

static int operator_char(char c) {
    return c && strchr("=:+-*/%&|^~!<>?@.", c);
}

/* Avoid interpreting embedded text whose delimiters require a language parser. */
static int opaque(const char *src, const char *lang) {
    if (among(lang, "cfperl ruby microphp") && strstr(src, "<<")) return 1;
    if (among(lang, "lua microlua") && (strstr(src, "[[") || strstr(src, "[="))) return 1;
    if (among(lang, "swift rust microcpp") && (strstr(src, "#\"") || strstr(src, "R\""))) return 1;
    if (among(lang, "microzig") && strstr(src, "\\\\")) return 1;
    if (among(lang, "microjulia micronim") && (strstr(src, "#=") || strstr(src, "#["))) return 1;
    return 0;
}

void format_language(FILE *out, const char *src, const char *lang,
                     FmtLayout l, int indent) {
    if (indent >= 0) l.indent = indent;
    if (among(lang, "dynamo microfortran")) l.indent = -1;
    size_t levels[256] = {0};
    int nesting = 0;
    const char *p = src;
    int depth = 0, parens = 0, start = 1;
    if (opaque(src, lang)) {
        fputs(src, out);
        p += strlen(p);
    }
    while (*p) {
        const char *gap = p;
        while (horizontal(*p)) p++;
        if (!*p || *p == '\n' || *p == '\r') {
            if (!l.trim) fwrite(gap, 1, p - gap, out);
            if (*p) fputc(*p++, out);
            start = 1;
            continue;
        }
        int assignment = l.assignment && *p == '=' && !operator_char(p[1]) &&
                         (p == src || !operator_char(p[-1])) &&
                         !(parens && among(lang, "python micropython fab"));
        int brace = l.braces && *p == '{' && !start && p > src && p[-1] == ')';
        if (start && l.indent >= 0 && !parens) {
            int n = depth - (*p == '}' && depth > 0);
            if (!l.braces) {
                /* Infer levels from the original leading columns. Retain
                 * continuations and comments in indentation-sensitive code. */
                if (!strncmp(p, l.comment, strlen(l.comment))) {
                    fwrite(gap, 1, p - gap, out);
                    n = 0;
                } else {
                    size_t column = 0;
                    for (const char *q = gap; q < p; q++)
                        column += *q == '\t' ? 8 - column % 8 : 1;
                    while (nesting && column < levels[nesting]) nesting--;
                    if (column > levels[nesting]) {
                        if (nesting == 255) die("too many indentation levels");
                        levels[++nesting] = column;
                    }
                    n = nesting;
                }
            }
            if (l.indent) fprintf(out, "%*s", n * l.indent, "");
            else while (n-- > 0) fputc('\t', out);
        } else if (brace || (assignment && !start)) fputc(' ', out);
        else fwrite(gap, 1, p - gap, out);
        start = 0;
        const char *end = p + 1;
        if (!strncmp(p, l.comment, strlen(l.comment)) ||
            (*p == '/' && among(lang, "microjs ts swift") && p[1] != '*') ||
            (*p == '#' && among(lang, "microcpp microcsharp holyc microphp"))) {
            end = p + strcspn(p, "\r\n");
            if (l.trim) while (end > p && horizontal(end[-1])) end--;
        } else if (l.block_comments && !strncmp(p, "/*", 2)) {
            const char *close = strstr(p + 2, "*/");
            end = close ? close + 2 : p + strlen(p);
        } else if ((*p == '"' && p > src && p[-1] == 'r' && !strcmp(lang, "rust")) ||
                   (*p == '`' && !strcmp(lang, "microgo"))) {
            /* A trailing backslash does not escape a raw string delimiter. */
            const char *close = strchr(p + 1, *p);
            end = close ? close + 1 : p + strlen(p);
        } else if (strchr("\"'\x60", *p) && !(isalpha((unsigned char)p[1]) &&
                   *p == '\'' && !strcmp(lang, "rust") && p[2] != '\'')) {
            end = quoted(p, lang, 0);
        } else if (assignment || (l.commas && *p == ',')) {
            fputc(*p++, out);
            while (horizontal(*p)) p++;
            if (*p && !strchr("\r\n)]},;", *p)) fputc(' ', out);
            continue;
        } else if (*p == '{') depth++;
        else if (*p == '}' && depth) depth--;
        else if (*p == '(' || *p == '[') parens++;
        else if ((*p == ')' || *p == ']') && parens) parens--;
        fwrite(p, 1, end - p, out);
        p = end;
    }
    if (p != src && p[-1] != '\n') fputc('\n', out);
}
