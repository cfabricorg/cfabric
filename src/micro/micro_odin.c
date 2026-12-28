#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void odin_skip_ws(const char **p) {
    while (**p == ' ' || **p == '\t') (*p)++;
}

static void odin_emit_expr(MicroBuf *out, const char *s, size_t len) {
    /* Copy expression, replacing true/false if standalone identifiers */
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

static void odin_emit_params(MicroBuf *out, const char *params, size_t len) {
    if (len == 0) {
        mb_puts(out, "void");
        return;
    }
    /* Split by comma; handle `a, b: int` as well as `a: int, b: int` */
    char buf[512];
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, params, len);
    buf[len] = '\0';

    /* Collect parameter names; when `: type` is seen, emit `int64_t name` for all pending */
    char pending[16][64];
    int npend = 0;
    int first = 1;
    char *tok = strtok(buf, ",");
    while (tok) {
        while (*tok == ' ' || *tok == '\t') tok++;
        char *colon = strchr(tok, ':');
        if (colon) {
            *colon = '\0';
            char *name = tok;
            size_t nlen = strlen(name);
            while (nlen > 0 && (name[nlen - 1] == ' ' || name[nlen - 1] == '\t')) name[--nlen] = '\0';
            if (npend < 16 && nlen > 0) {
                snprintf(pending[npend++], 64, "%s", name);
            }
            for (int i = 0; i < npend; i++) {
                if (!first) mb_puts(out, ", ");
                mb_printf(out, "int64_t %s", pending[i]);
                first = 0;
            }
            npend = 0;
        } else {
            size_t nlen = strlen(tok);
            while (nlen > 0 && (tok[nlen - 1] == ' ' || tok[nlen - 1] == '\t')) tok[--nlen] = '\0';
            if (npend < 16 && nlen > 0) {
                snprintf(pending[npend++], 64, "%s", tok);
            }
        }
        tok = strtok(NULL, ",");
    }
    for (int i = 0; i < npend; i++) {
        if (!first) mb_puts(out, ", ");
        mb_printf(out, "int64_t %s", pending[i]);
        first = 0;
    }
    if (first) mb_puts(out, "void");
}

void micro_odin_to_c(const char *src, MicroBuf *out) {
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
        odin_skip_ws(&s);
        size_t slen = strlen(s);
        while (slen > 0 && (s[slen - 1] == ' ' || s[slen - 1] == '\t' || s[slen - 1] == '\r')) slen--;
        if (slen == 0) continue;

        char t[1024];
        memcpy(t, s, slen);
        t[slen] = '\0';

        /* Skip package and import lines */
        if (CF_CSTR_PREFIX(t, "package ") || CF_CSTR_PREFIX(t, "import ")) continue;

        /* Procedure definition: `name :: proc(...) -> type {` or `main :: proc() {` */
        char *dcolon = strstr(t, "::");
        if (dcolon) {
            const char *after = dcolon + 2;
            odin_skip_ws(&after);
            if (CF_CSTR_PREFIX(after, "proc")) {
                char fname[128];
                size_t fnlen = (size_t)(dcolon - t);
                while (fnlen > 0 && (t[fnlen - 1] == ' ' || t[fnlen - 1] == '\t')) fnlen--;
                if (fnlen >= sizeof(fname)) fnlen = sizeof(fname) - 1;
                memcpy(fname, t, fnlen);
                fname[fnlen] = '\0';

                const char *lp = strchr(after, '(');
                const char *rp = lp ? strchr(lp, ')') : NULL;
                if (lp && rp) {
                    if (strcmp(fname, "main") == 0) {
                        mb_puts(out, "int main(void) {\n");
                    } else {
                        mb_printf(out, "int64_t %s(", fname);
                        odin_emit_params(out, lp + 1, (size_t)(rp - lp - 1));
                        mb_puts(out, ") {\n");
                    }
                    continue;
                }
            }
        }

        /* Closing brace */
        if (strcmp(t, "}") == 0) {
            mb_puts(out, "}\n");
            continue;
        }

        /* `} else if cond {` or `} else {` */
        if (CF_CSTR_PREFIX(t, "} else if ")) {
            const char *cond = t + 10;
            size_t clen = strlen(cond);
            if (clen > 0 && cond[clen - 1] == '{') clen--;
            while (clen > 0 && (cond[clen - 1] == ' ' || cond[clen - 1] == '\t')) clen--;
            mb_puts(out, "} else if (");
            odin_emit_expr(out, cond, clen);
            mb_puts(out, ") {\n");
            continue;
        }
        if (strcmp(t, "} else {") == 0) {
            mb_puts(out, "} else {\n");
            continue;
        }

        /* `if cond {` */
        if (CF_CSTR_PREFIX(t, "if ") && t[slen - 1] == '{') {
            const char *cond = t + 3;
            size_t clen = slen - 4;
            while (clen > 0 && (cond[clen - 1] == ' ' || cond[clen - 1] == '\t')) clen--;
            mb_puts(out, "if (");
            odin_emit_expr(out, cond, clen);
            mb_puts(out, ") {\n");
            continue;
        }

        /* `for ... {` */
        if (CF_CSTR_PREFIX(t, "for ") && t[slen - 1] == '{') {
            const char *body = t + 4;
            size_t blen = slen - 5;
            while (blen > 0 && (body[blen - 1] == ' ' || body[blen - 1] == '\t')) blen--;
            char fbuf[512];
            if (blen >= sizeof(fbuf)) blen = sizeof(fbuf) - 1;
            memcpy(fbuf, body, blen);
            fbuf[blen] = '\0';

            char *in_kw = strstr(fbuf, " in ");
            if (in_kw) {
                *in_kw = '\0';
                char *var = fbuf;
                while (*var == ' ' || *var == '\t') var++;
                char *range = in_kw + 4;
                while (*range == ' ' || *range == '\t') range++;
                char *dots_eq = strstr(range, "..=");
                char *dots_lt = strstr(range, "..<");
                if (dots_eq) {
                    *dots_eq = '\0';
                    mb_printf(out, "for (int64_t %s = ", var);
                    odin_emit_expr(out, range, strlen(range));
                    mb_printf(out, "; %s <= ", var);
                    odin_emit_expr(out, dots_eq + 3, strlen(dots_eq + 3));
                    mb_printf(out, "; %s++) {\n", var);
                    continue;
                } else if (dots_lt) {
                    *dots_lt = '\0';
                    mb_printf(out, "for (int64_t %s = ", var);
                    odin_emit_expr(out, range, strlen(range));
                    mb_printf(out, "; %s < ", var);
                    odin_emit_expr(out, dots_lt + 3, strlen(dots_lt + 3));
                    mb_printf(out, "; %s++) {\n", var);
                    continue;
                }
            }

            /* C-style `for i := 0; i < n; i += 1` */
            char *semi1 = strchr(fbuf, ';');
            if (semi1) {
                *semi1 = '\0';
                char *init = fbuf;
                char *rest = semi1 + 1;
                char *col_eq = strstr(init, ":=");
                mb_puts(out, "for (");
                if (col_eq) {
                    *col_eq = '\0';
                    mb_printf(out, "int64_t %s = ", init);
                    odin_emit_expr(out, col_eq + 2, strlen(col_eq + 2));
                } else {
                    odin_emit_expr(out, init, strlen(init));
                }
                mb_puts(out, "; ");
                odin_emit_expr(out, rest, strlen(rest));
                mb_puts(out, ") {\n");
                continue;
            }

            /* While-style `for cond {` */
            mb_puts(out, "while (");
            odin_emit_expr(out, fbuf, strlen(fbuf));
            mb_puts(out, ") {\n");
            continue;
        }
        if (strcmp(t, "for {") == 0) {
            mb_puts(out, "while (1) {\n");
            continue;
        }

        /* `fmt.println(expr)` */
        if (CF_CSTR_PREFIX(t, "fmt.println(") && t[slen - 1] == ')') {
            mb_puts(out, "printf(\"%lld\\n\", (long long)(");
            odin_emit_expr(out, t + 12, slen - 13);
            mb_puts(out, "));\n");
            continue;
        }
        if (CF_CSTR_PREFIX(t, "fmt.printf(") && t[slen - 1] == ')') {
            mb_puts(out, "printf(");
            odin_emit_expr(out, t + 11, slen - 12);
            mb_puts(out, ");\n");
            continue;
        }

        /* `return expr` */
        if (CF_CSTR_PREFIX(t, "return ")) {
            mb_puts(out, "return ");
            odin_emit_expr(out, t + 7, slen - 7);
            mb_puts(out, ";\n");
            continue;
        }
        if (strcmp(t, "return") == 0) {
            mb_puts(out, "return;\n");
            continue;
        }

        /* Array declaration: `arr := [N]int{...}` or `arr: [N]int` */
        char *col_eq = strstr(t, ":=");
        if (col_eq) {
            *col_eq = '\0';
            char *lhs = t;
            size_t lhslen = strlen(lhs);
            while (lhslen > 0 && (lhs[lhslen - 1] == ' ' || lhs[lhslen - 1] == '\t')) lhs[--lhslen] = '\0';
            char *rhs = col_eq + 2;
            while (*rhs == ' ' || *rhs == '\t') rhs++;

            if (rhs[0] == '[') {
                char *rb = strchr(rhs, ']');
                char *lb = strchr(rhs, '{');
                if (rb && lb) {
                    *rb = '\0';
                    mb_printf(out, "int64_t %s[%s] = ", lhs, rhs + 1);
                    odin_emit_expr(out, lb, strlen(lb));
                    mb_puts(out, ";\n");
                    continue;
                }
            }
            mb_printf(out, "int64_t %s = ", lhs);
            odin_emit_expr(out, rhs, strlen(rhs));
            mb_puts(out, ";\n");
            continue;
        }

        /* Typed declaration: `x: int = expr` or `arr: [N]int` */
        char *colon = strchr(t, ':');
        if (colon && colon[1] != '=' && colon[1] != ':') {
            *colon = '\0';
            char *lhs = t;
            size_t lhslen = strlen(lhs);
            while (lhslen > 0 && (lhs[lhslen - 1] == ' ' || lhs[lhslen - 1] == '\t')) lhs[--lhslen] = '\0';
            char *rhs = colon + 1;
            while (*rhs == ' ' || *rhs == '\t') rhs++;
            if (rhs[0] == '[') {
                char *rb = strchr(rhs, ']');
                if (rb) {
                    *rb = '\0';
                    mb_printf(out, "int64_t %s[%s] = {0};\n", lhs, rhs + 1);
                    continue;
                }
            }
            char *eq = strchr(rhs, '=');
            if (eq) {
                mb_printf(out, "int64_t %s = ", lhs);
                odin_emit_expr(out, eq + 1, strlen(eq + 1));
                mb_puts(out, ";\n");
            } else {
                mb_printf(out, "int64_t %s = 0;\n", lhs);
            }
            continue;
        }

        /* General statement */
        odin_emit_expr(out, t, slen);
        mb_puts(out, ";\n");
    }
}
