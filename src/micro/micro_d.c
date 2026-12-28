#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void d_skip_ws(const char **p) {
    while (**p == ' ' || **p == '\t') (*p)++;
}

static void d_emit_expr(MicroBuf *out, const char *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        if (isalpha((unsigned char)s[i]) || s[i] == '_') {
            size_t start = i;
            while (i < len && (isalnum((unsigned char)s[i]) || s[i] == '_')) i++;
            size_t wlen = i - start;
            if (wlen == 4 && strncmp(s + start, "true", 4) == 0) {
                mb_puts(out, "1");
            } else if (wlen == 5 && strncmp(s + start, "false", 5) == 0) {
                mb_puts(out, "0");
            } else {
                mb_putn(out, s + start, wlen);
            }
        } else {
            mb_putc(out, s[i++]);
        }
    }
}

void micro_d_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    const char *p = src;
    int in_block_comment = 0;

    while (*p) {
        CfStr raw = micro_next_line(&p);
        char line[1024];
        size_t llen = 0;
        int in_str = 0;

        for (size_t i = 0; i < raw.len && llen + 1 < sizeof(line); i++) {
            if (in_block_comment) {
                if (raw.ptr[i] == '*' && i + 1 < raw.len && raw.ptr[i + 1] == '/') {
                    in_block_comment = 0;
                    i++;
                }
                continue;
            }
            if (!in_str && raw.ptr[i] == '/' && i + 1 < raw.len && raw.ptr[i + 1] == '/') {
                break;
            }
            if (!in_str && raw.ptr[i] == '/' && i + 1 < raw.len && raw.ptr[i + 1] == '*') {
                in_block_comment = 1;
                i++;
                continue;
            }
            if (raw.ptr[i] == '"' && (i == 0 || raw.ptr[i - 1] != '\\')) in_str = !in_str;
            line[llen++] = raw.ptr[i];
        }
        line[llen] = '\0';

        const char *s = line;
        d_skip_ws(&s);
        size_t slen = strlen(s);
        while (slen > 0 && (s[slen - 1] == ' ' || s[slen - 1] == '\t' || s[slen - 1] == '\r')) slen--;
        if (slen == 0) continue;

        char t[1024];
        memcpy(t, s, slen);
        t[slen] = '\0';

        /* Skip import / module declarations */
        if (CF_CSTR_PREFIX(t, "import ") || CF_CSTR_PREFIX(t, "module ")) continue;

        /* `void main() {` or `void main()` */
        if (CF_CSTR_PREFIX(t, "void main(")) {
            if (t[slen - 1] == '{') mb_puts(out, "int main(void) {\n");
            else mb_puts(out, "int main(void)\n");
            continue;
        }

        /* `foreach (i; a .. b) {` */
        if (CF_CSTR_PREFIX(t, "foreach") && (t[7] == ' ' || t[7] == '(')) {
            const char *lp = strchr(t, '(');
            const char *rp = lp ? strrchr(t, ')') : NULL;
            if (lp && rp && rp > lp) {
                char fbuf[512];
                size_t flen = (size_t)(rp - lp - 1);
                if (flen >= sizeof(fbuf)) flen = sizeof(fbuf) - 1;
                memcpy(fbuf, lp + 1, flen);
                fbuf[flen] = '\0';
                char *semi = strchr(fbuf, ';');
                char *dots = semi ? strstr(semi + 1, "..") : NULL;
                if (semi && dots) {
                    *semi = '\0';
                    *dots = '\0';
                    char *var = fbuf;
                    while (*var == ' ' || *var == '\t') var++;
                    char *lo = semi + 1;
                    while (*lo == ' ' || *lo == '\t') lo++;
                    char *hi = dots + 2;
                    while (*hi == ' ' || *hi == '\t') hi++;
                    mb_printf(out, "for (int64_t %s = ", var);
                    d_emit_expr(out, lo, strlen(lo));
                    mb_printf(out, "; %s < ", var);
                    d_emit_expr(out, hi, strlen(hi));
                    mb_printf(out, "; %s++) {\n", var);
                    continue;
                }
            }
        }

        /* `writeln(expr);` */
        if (CF_CSTR_PREFIX(t, "writeln(") && slen >= 10 && t[slen - 2] == ')' && t[slen - 1] == ';') {
            mb_puts(out, "printf(\"%lld\\n\", (long long)(");
            d_emit_expr(out, t + 8, slen - 10);
            mb_puts(out, "));\n");
            continue;
        }

        /* `auto x = expr;` */
        if (CF_CSTR_PREFIX(t, "auto ")) {
            mb_puts(out, "int64_t ");
            d_emit_expr(out, t + 5, slen - 5);
            mb_putc(out, '\n');
            continue;
        }

        /* D static array: `int[4] a = [1, 2, 3, 4];` or `long[4] a = ...;` */
        if ((CF_CSTR_PREFIX(t, "int[") || CF_CSTR_PREFIX(t, "long[")) && strchr(t, ']')) {
            char *lb = strchr(t, '[');
            char *rb = strchr(lb, ']');
            if (lb && rb) {
                *lb = '\0';
                *rb = '\0';
                char *rest = rb + 1;
                while (*rest == ' ' || *rest == '\t') rest++;
                char *eq = strchr(rest, '=');
                if (eq) {
                    *eq = '\0';
                    char *name = rest;
                    size_t nlen = strlen(name);
                    while (nlen > 0 && (name[nlen - 1] == ' ' || name[nlen - 1] == '\t')) name[--nlen] = '\0';
                    char *rhs = eq + 1;
                    while (*rhs == ' ' || *rhs == '\t') rhs++;
                    mb_printf(out, "int64_t %s[%s] = ", name, lb + 1);
                    for (size_t i = 0; rhs[i]; i++) {
                        if (rhs[i] == '[') mb_putc(out, '{');
                        else if (rhs[i] == ']') mb_putc(out, '}');
                        else mb_putc(out, rhs[i]);
                    }
                    mb_putc(out, '\n');
                    continue;
                }
            }
        }

        /* General C-compatible statement/declaration */
        d_emit_expr(out, t, slen);
        mb_putc(out, '\n');
    }
}
