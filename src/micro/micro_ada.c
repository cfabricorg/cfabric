#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void ada_skip_ws(const char **p) {
    while (**p == ' ' || **p == '\t') (*p)++;
}

static void ada_emit_expr(MicroBuf *out, const char *s, size_t len, int is_cond) {
    size_t i = 0;
    while (i < len) {
        /* Hex literal 16#...# */
        if (i + 3 < len && s[i] == '1' && s[i + 1] == '6' && s[i + 2] == '#') {
            i += 3;
            mb_puts(out, "0x");
            while (i < len && s[i] != '#') {
                mb_putc(out, s[i++]);
            }
            if (i < len && s[i] == '#') i++;
            continue;
        }
        if (s[i] == '/' && i + 1 < len && s[i + 1] == '=') {
            mb_puts(out, "!=");
            i += 2;
            continue;
        }
        if (is_cond && s[i] == '=' && (i == 0 || (s[i - 1] != '<' && s[i - 1] != '>' && s[i - 1] != ':' && s[i - 1] != '/'))) {
            mb_puts(out, "==");
            i++;
            continue;
        }
        if (isalpha((unsigned char)s[i]) || s[i] == '_') {
            size_t start = i;
            while (i < len && (isalnum((unsigned char)s[i]) || s[i] == '_')) i++;
            size_t wlen = i - start;
            if (wlen == 3 && strncmp(s + start, "mod", 3) == 0) {
                mb_puts(out, "%");
            } else if (wlen == 3 && strncmp(s + start, "rem", 3) == 0) {
                mb_puts(out, "%");
            } else if (wlen == 3 && strncmp(s + start, "and", 3) == 0) {
                mb_puts(out, "&&");
            } else if (wlen == 2 && strncmp(s + start, "or", 2) == 0) {
                mb_puts(out, "||");
            } else if (wlen == 3 && strncmp(s + start, "not", 3) == 0) {
                mb_puts(out, "!");
            } else if (wlen == 4 && strncmp(s + start, "True", 4) == 0) {
                mb_puts(out, "1");
            } else if (wlen == 5 && strncmp(s + start, "False", 5) == 0) {
                mb_puts(out, "0");
            } else {
                mb_putn(out, s + start, wlen);
            }
        } else {
            mb_putc(out, s[i++]);
        }
    }
}

static void ada_emit_params(MicroBuf *out, const char *params, size_t len) {
    if (len == 0) {
        mb_puts(out, "void");
        return;
    }
    char buf[512];
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, params, len);
    buf[len] = '\0';

    int first = 1;
    char *tok = strtok(buf, ";");
    while (tok) {
        char *colon = strchr(tok, ':');
        if (colon) {
            *colon = '\0';
            /* Support `A, B : Integer` */
            char *p = tok;
            while (*p) {
                while (*p == ' ' || *p == '\t' || *p == ',') p++;
                if (!*p) break;
                char *start = p;
                while (*p && *p != ',' && *p != ' ' && *p != '\t') p++;
                if (!first) mb_puts(out, ", ");
                mb_puts(out, "int64_t ");
                mb_putn(out, start, (size_t)(p - start));
                first = 0;
            }
        }
        tok = strtok(NULL, ";");
    }
    if (first) mb_puts(out, "void");
}

void micro_ada_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    const char *p = src;

    while (*p) {
        CfStr raw = micro_next_line(&p);
        char line[1024];
        size_t llen = 0;
        int in_str = 0;

        for (size_t i = 0; i < raw.len && llen + 1 < sizeof(line); i++) {
            if (!in_str && raw.ptr[i] == '-' && i + 1 < raw.len && raw.ptr[i + 1] == '-') break;
            if (raw.ptr[i] == '"' && (i == 0 || raw.ptr[i - 1] != '\\')) in_str = !in_str;
            line[llen++] = raw.ptr[i];
        }
        line[llen] = '\0';

        const char *s = line;
        ada_skip_ws(&s);
        size_t slen = strlen(s);
        while (slen > 0 && (s[slen - 1] == ' ' || s[slen - 1] == '\t' || s[slen - 1] == '\r')) slen--;
        if (slen == 0) continue;

        char t[1024];
        memcpy(t, s, slen);
        t[slen] = '\0';

        /* Skip with / use / begin */
        if (CF_CSTR_PREFIX(t, "with ") || CF_CSTR_PREFIX(t, "use ") || strcmp(t, "begin") == 0) continue;

        /* `procedure Main is` */
        if (CF_CSTR_PREFIX(t, "procedure ")) {
            mb_puts(out, "int main(void) {\n");
            continue;
        }

        /* `function Name(...) return Integer is` */
        if (CF_CSTR_PREFIX(t, "function ")) {
            const char *lp = strchr(t + 9, '(');
            const char *rp = lp ? strchr(lp, ')') : NULL;
            char fname[128];
            size_t fnlen = lp ? (size_t)(lp - (t + 9)) : 0;
            while (fnlen > 0 && (t[9 + fnlen - 1] == ' ' || t[9 + fnlen - 1] == '\t')) fnlen--;
            if (fnlen >= sizeof(fname)) fnlen = sizeof(fname) - 1;
            memcpy(fname, t + 9, fnlen);
            fname[fnlen] = '\0';
            mb_printf(out, "int64_t %s(", fname);
            if (lp && rp) ada_emit_params(out, lp + 1, (size_t)(rp - lp - 1));
            else mb_puts(out, "void");
            mb_puts(out, ") {\n");
            continue;
        }

        /* `end ...;` */
        if (CF_CSTR_PREFIX(t, "end ") || strcmp(t, "end;") == 0) {
            mb_puts(out, "}\n");
            continue;
        }

        /* `for I in A .. B loop` */
        if (CF_CSTR_PREFIX(t, "for ")) {
            char *in_kw = strstr(t + 4, " in ");
            char *loop_kw = strstr(t, " loop");
            if (in_kw && loop_kw) {
                *in_kw = '\0';
                *loop_kw = '\0';
                char *var = t + 4;
                while (*var == ' ' || *var == '\t') var++;
                char *dots = strstr(in_kw + 4, "..");
                if (dots) {
                    *dots = '\0';
                    char *lo = in_kw + 4;
                    char *hi = dots + 2;
                    mb_printf(out, "for (int64_t %s = ", var);
                    ada_emit_expr(out, lo, strlen(lo), 0);
                    mb_printf(out, "; %s <= ", var);
                    ada_emit_expr(out, hi, strlen(hi), 0);
                    mb_printf(out, "; %s++) {\n", var);
                    continue;
                }
            }
        }

        /* `while Cond loop` */
        if (CF_CSTR_PREFIX(t, "while ")) {
            char *loop_kw = strstr(t, " loop");
            if (loop_kw) {
                *loop_kw = '\0';
                mb_puts(out, "while (");
                ada_emit_expr(out, t + 6, strlen(t + 6), 1);
                mb_puts(out, ") {\n");
                continue;
            }
        }

        /* `if Cond then` / `elsif Cond then` / `else` */
        if (CF_CSTR_PREFIX(t, "if ")) {
            char *then_kw = strstr(t, " then");
            if (then_kw) {
                *then_kw = '\0';
                mb_puts(out, "if (");
                ada_emit_expr(out, t + 3, strlen(t + 3), 1);
                mb_puts(out, ") {\n");
                continue;
            }
        }
        if (CF_CSTR_PREFIX(t, "elsif ")) {
            char *then_kw = strstr(t, " then");
            if (then_kw) {
                *then_kw = '\0';
                mb_puts(out, "} else if (");
                ada_emit_expr(out, t + 6, strlen(t + 6), 1);
                mb_puts(out, ") {\n");
                continue;
            }
        }
        if (strcmp(t, "else") == 0) {
            mb_puts(out, "} else {\n");
            continue;
        }

        /* `Put_Line(Integer'Image(Expr));` or `Put_Line(Expr);` */
        if (CF_CSTR_PREFIX(t, "Put_Line(")) {
            const char *arg = t + 9;
            size_t alen = slen - 9;
            if (alen >= 2 && arg[alen - 1] == ';' && arg[alen - 2] == ')') alen -= 2;
            const char *img = strstr(arg, "Integer'Image(");
            if (img == arg && alen > 15 && arg[alen - 1] == ')') {
                arg += 14;
                alen -= 15;
            }
            mb_puts(out, "printf(\"%lld\\n\", (long long)(");
            ada_emit_expr(out, arg, alen, 0);
            mb_puts(out, "));\n");
            continue;
        }

        /* `return Expr;` */
        if (CF_CSTR_PREFIX(t, "return ")) {
            mb_puts(out, "return ");
            ada_emit_expr(out, t + 7, slen - 7, 0);
            mb_putc(out, '\n');
            continue;
        }

        /* Declaration: `X : Integer := Expr;` or `X : Integer;` */
        char *colon = strchr(t, ':');
        if (colon && colon[1] != '=') {
            *colon = '\0';
            char *name = t;
            size_t nlen = strlen(name);
            while (nlen > 0 && (name[nlen - 1] == ' ' || name[nlen - 1] == '\t')) name[--nlen] = '\0';
            char *assign = strstr(colon + 1, ":=");
            if (assign) {
                mb_printf(out, "int64_t %s = ", name);
                ada_emit_expr(out, assign + 2, strlen(assign + 2), 0);
                mb_putc(out, '\n');
            } else {
                mb_printf(out, "int64_t %s = 0;\n", name);
            }
            continue;
        }

        /* Assignment: `X := Expr;` */
        char *assign = strstr(t, ":=");
        if (assign) {
            *assign = '\0';
            mb_puts(out, t);
            mb_puts(out, " = ");
            ada_emit_expr(out, assign + 2, strlen(assign + 2), 0);
            mb_putc(out, '\n');
            continue;
        }

        ada_emit_expr(out, t, slen, 0);
        mb_putc(out, '\n');
    }
}
