#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void mojo_emit_expr(MicroBuf *out, const char *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        if (s[i] == '/' && i + 1 < len && s[i + 1] == '/') {
            mb_putc(out, '/');
            i += 2;
            continue;
        }
        if (isalpha((unsigned char)s[i]) || s[i] == '_') {
            size_t start = i;
            while (i < len && (isalnum((unsigned char)s[i]) || s[i] == '_')) i++;
            size_t wlen = i - start;
            if (wlen == 3 && strncmp(s + start, "and", 3) == 0) mb_puts(out, "&&");
            else if (wlen == 2 && strncmp(s + start, "or", 2) == 0) mb_puts(out, "||");
            else if (wlen == 3 && strncmp(s + start, "not", 3) == 0) mb_puts(out, "!");
            else if (wlen == 4 && strncmp(s + start, "True", 4) == 0) mb_puts(out, "1");
            else if (wlen == 5 && strncmp(s + start, "False", 5) == 0) mb_puts(out, "0");
            else mb_putn(out, s + start, wlen);
        } else {
            mb_putc(out, s[i++]);
        }
    }
}

static void mojo_emit_params(MicroBuf *out, const char *params, size_t len) {
    if (len == 0) {
        mb_puts(out, "void");
        return;
    }
    char buf[512];
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, params, len);
    buf[len] = '\0';

    int first = 1;
    char *tok = strtok(buf, ",");
    while (tok) {
        while (*tok == ' ' || *tok == '\t') tok++;
        char *colon = strchr(tok, ':');
        if (colon) *colon = '\0';
        size_t nlen = strlen(tok);
        while (nlen > 0 && (tok[nlen - 1] == ' ' || tok[nlen - 1] == '\t')) tok[--nlen] = '\0';
        if (nlen > 0) {
            if (!first) mb_puts(out, ", ");
            mb_printf(out, "int64_t %s", tok);
            first = 0;
        }
        tok = strtok(NULL, ",");
    }
    if (first) mb_puts(out, "void");
}

void micro_mojo_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    const char *p = src;
    int indent_stack[64];
    int sp = 0;
    indent_stack[0] = 0;

    while (*p) {
        CfStr raw = micro_next_line(&p);
        char line[1024];
        size_t llen = 0;
        int in_str = 0;

        for (size_t i = 0; i < raw.len && llen + 1 < sizeof(line); i++) {
            if (!in_str && raw.ptr[i] == '#') break;
            if (raw.ptr[i] == '"' && (i == 0 || raw.ptr[i - 1] != '\\')) in_str = !in_str;
            line[llen++] = raw.ptr[i];
        }
        line[llen] = '\0';

        int indent = 0;
        const char *s = line;
        while (*s == ' ' || *s == '\t') {
            indent += (*s == '\t') ? 4 : 1;
            s++;
        }
        size_t slen = strlen(s);
        while (slen > 0 && (s[slen - 1] == ' ' || s[slen - 1] == '\t' || s[slen - 1] == '\r')) slen--;
        if (slen == 0) continue;

        char t[1024];
        memcpy(t, s, slen);
        t[slen] = '\0';

        while (sp > 0 && indent < indent_stack[sp]) {
            mb_puts(out, "}\n");
            sp--;
        }

        if (CF_CSTR_PREFIX(t, "from ") || CF_CSTR_PREFIX(t, "import ")) continue;

        /* `fn name(...) -> Int:` or `def name(...):` */
        if (CF_CSTR_PREFIX(t, "fn ") || CF_CSTR_PREFIX(t, "def ")) {
            const char *fstart = (t[0] == 'f') ? t + 3 : t + 4;
            const char *lp = strchr(fstart, '(');
            const char *rp = lp ? strchr(lp, ')') : NULL;
            if (lp && rp) {
                char fname[128];
                size_t fnlen = (size_t)(lp - fstart);
                while (fnlen > 0 && (fstart[fnlen - 1] == ' ' || fstart[fnlen - 1] == '\t')) fnlen--;
                if (fnlen >= sizeof(fname)) fnlen = sizeof(fname) - 1;
                memcpy(fname, fstart, fnlen);
                fname[fnlen] = '\0';
                if (strcmp(fname, "main") == 0) {
                    mb_puts(out, "int main(void) {\n");
                } else {
                    mb_printf(out, "int64_t %s(", fname);
                    mojo_emit_params(out, lp + 1, (size_t)(rp - lp - 1));
                    mb_puts(out, ") {\n");
                }
                if (sp + 1 < 64) indent_stack[++sp] = indent + 1;
                continue;
            }
        }

        /* `for i in range(...):` */
        if (CF_CSTR_PREFIX(t, "for ") && t[slen - 1] == ':') {
            char *in_kw = strstr(t + 4, " in range(");
            if (in_kw) {
                *in_kw = '\0';
                char *var = t + 4;
                while (*var == ' ' || *var == '\t') var++;
                char *args = in_kw + 10;
                char *rp = strrchr(args, ')');
                if (rp) *rp = '\0';
                char *comma = strchr(args, ',');
                if (comma) {
                    *comma = '\0';
                    mb_printf(out, "for (int64_t %s = ", var);
                    mojo_emit_expr(out, args, strlen(args));
                    mb_printf(out, "; %s < ", var);
                    mojo_emit_expr(out, comma + 1, strlen(comma + 1));
                    mb_printf(out, "; %s++) {\n", var);
                } else {
                    mb_printf(out, "for (int64_t %s = 0; %s < ", var, var);
                    mojo_emit_expr(out, args, strlen(args));
                    mb_printf(out, "; %s++) {\n", var);
                }
                if (sp + 1 < 64) indent_stack[++sp] = indent + 1;
                continue;
            }
        }

        /* `while cond:` */
        if (CF_CSTR_PREFIX(t, "while ") && t[slen - 1] == ':') {
            mb_puts(out, "while (");
            mojo_emit_expr(out, t + 6, slen - 7);
            mb_puts(out, ") {\n");
            if (sp + 1 < 64) indent_stack[++sp] = indent + 1;
            continue;
        }

        /* `if cond:` / `elif cond:` / `else:` */
        if (CF_CSTR_PREFIX(t, "if ") && t[slen - 1] == ':') {
            mb_puts(out, "if (");
            mojo_emit_expr(out, t + 3, slen - 4);
            mb_puts(out, ") {\n");
            if (sp + 1 < 64) indent_stack[++sp] = indent + 1;
            continue;
        }
        if (CF_CSTR_PREFIX(t, "elif ") && t[slen - 1] == ':') {
            mb_puts(out, "else if (");
            mojo_emit_expr(out, t + 5, slen - 6);
            mb_puts(out, ") {\n");
            if (sp + 1 < 64) indent_stack[++sp] = indent + 1;
            continue;
        }
        if (strcmp(t, "else:") == 0) {
            mb_puts(out, "else {\n");
            if (sp + 1 < 64) indent_stack[++sp] = indent + 1;
            continue;
        }

        /* `print(expr)` */
        if (CF_CSTR_PREFIX(t, "print(") && t[slen - 1] == ')') {
            mb_puts(out, "printf(\"%lld\\n\", (long long)(");
            mojo_emit_expr(out, t + 6, slen - 7);
            mb_puts(out, "));\n");
            continue;
        }

        /* `return expr` */
        if (CF_CSTR_PREFIX(t, "return ")) {
            mb_puts(out, "return ");
            mojo_emit_expr(out, t + 7, slen - 7);
            mb_puts(out, ";\n");
            continue;
        }

        /* `var x = expr` / `let x = expr` / `var x: Int = expr` */
        if (CF_CSTR_PREFIX(t, "var ") || CF_CSTR_PREFIX(t, "let ")) {
            const char *rest = t + 4;
            const char *colon = strchr(rest, ':');
            const char *eq = strchr(rest, '=');
            if (colon && (!eq || colon < eq)) {
                mb_printf(out, "int64_t %.*s = ", (int)(colon - rest), rest);
                if (eq) mojo_emit_expr(out, eq + 1, strlen(eq + 1));
                else mb_puts(out, "0");
                mb_puts(out, ";\n");
            } else {
                mb_puts(out, "int64_t ");
                mojo_emit_expr(out, rest, strlen(rest));
                mb_puts(out, ";\n");
            }
            continue;
        }

        mojo_emit_expr(out, t, slen);
        mb_puts(out, ";\n");
    }

    while (sp > 0) {
        mb_puts(out, "}\n");
        sp--;
    }
}
