#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <string.h>

/* MicroGo (.go) -> C99 translator:
 * Supports: package ..., func name(a int32, b int32) int32 {, := inference,
 * var x int64, for i := 0; i < N; i++ {, if cond {, fmt.Println(...), return. */

static const char *go_map_type(const char *t, size_t n) {
    if (CF_STR_EQ_LIT(t, n, "int")) return "int64_t";
    if (CF_STR_EQ_LIT(t, n, "int32")) return "int32_t";
    if (CF_STR_EQ_LIT(t, n, "int64")) return "int64_t";
    if (CF_STR_EQ_LIT(t, n, "uint32")) return "uint32_t";
    if (CF_STR_EQ_LIT(t, n, "uint64")) return "uint64_t";
    if (CF_STR_EQ_LIT(t, n, "float32")) return "float";
    if (CF_STR_EQ_LIT(t, n, "float64")) return "double";
    if (CF_STR_EQ_LIT(t, n, "bool")) return "bool";
    return "int64_t";
}

void micro_go_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        if (len == 0 || CF_CSTR_PREFIX(line, "package ") || CF_CSTR_PREFIX(line, "import ")) {
            continue;
        }
        if (CF_STR_PREFIX_LIT(line, len, "func ")) {
            const char *lp = memchr(line + 5, '(', len - 5);
            const char *rp = lp ? memchr(lp, ')', (size_t)(line + len - lp)) : NULL;
            if (lp && rp) {
                char fname[64];
                size_t fnlen = (size_t)(lp - (line + 5));
                if (fnlen >= sizeof(fname)) fnlen = sizeof(fname) - 1;
                memcpy(fname, line + 5, fnlen);
                fname[fnlen] = '\0';
                const char *ret_type = (strcmp(fname, "main") == 0) ? "int" : "void";
                const char *rt = rp + 1;
                while (rt < line + len && isspace((unsigned char)*rt)) rt++;
                if (rt < line + len && *rt != '{') {
                    const char *re = rt;
                    while (re < line + len && (isalnum((unsigned char)*re) || *re == '_')) re++;
                    ret_type = go_map_type(rt, (size_t)(re - rt));
                }
                mb_printf(out, "%s %s(", ret_type, fname);
                const char *ap = lp + 1;
                bool first = true;
                while (ap < rp) {
                    while (ap < rp && (isspace((unsigned char)*ap) || *ap == ',')) ap++;
                    if (ap >= rp) break;
                    const char *an = ap;
                    while (ap < rp && (isalnum((unsigned char)*ap) || *ap == '_')) ap++;
                    size_t alen = (size_t)(ap - an);
                    while (ap < rp && isspace((unsigned char)*ap)) ap++;
                    const char *ts = ap;
                    while (ap < rp && (isalnum((unsigned char)*ap) || *ap == '_')) ap++;
                    const char *at = (ap > ts) ? go_map_type(ts, (size_t)(ap - ts)) : "int64_t";
                    if (!first) mb_puts(out, ", ");
                    first = false;
                    mb_printf(out, "%s %.*s", at, (int)alen, an);
                    while (ap < rp && *ap != ',') ap++;
                }
                if (first) mb_puts(out, "void");
                mb_puts(out, ") {\n");
            }
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "for ")) {
            const char *ce = strstr(line + 4, ":=");
            const char *lb = memchr(line, '{', len);
            if (ce && lb) {
                const char *vn = line + 4;
                size_t vlen = (size_t)(ce - vn);
                while (vlen > 0 && isspace((unsigned char)vn[vlen - 1])) vlen--;
                mb_printf(out, "    for (int64_t %.*s = %.*s) {\n", (int)vlen, vn, (int)(lb - (ce + 2)), ce + 2);
            } else {
                mb_printf(out, "    for (%.*s\n", (int)(len - 4), line + 4);
            }
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "if ")) {
            const char *lb = memchr(line, '{', len);
            if (lb) mb_printf(out, "    if (%.*s) {\n", (int)(lb - (line + 3)), line + 3);
            else mb_printf(out, "    %.*s\n", (int)len, line);
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "fmt.Println(")) {
            const char *rp = line + len;
            while (rp > line && (rp[-1] == ';' || rp[-1] == ')' || isspace((unsigned char)rp[-1]))) rp--;
            mb_printf(out, "    printf(\"%%lld\\n\", (long long)(%.*s));\n", (int)(rp - (line + 12)), line + 12);
        } else {
            const char *ce = strstr(line, ":=");
            if (ce && ce < line + len) {
                size_t vlen = (size_t)(ce - line);
                while (vlen > 0 && isspace((unsigned char)line[vlen - 1])) vlen--;
                mb_printf(out, "    int64_t %.*s = %.*s;\n", (int)vlen, line, (int)(line + len - (ce + 2)), ce + 2);
            } else if (line[len - 1] == '{' || line[len - 1] == '}') {
                mb_printf(out, "    %.*s\n", (int)len, line);
            } else {
                mb_printf(out, "    %.*s;\n", (int)len, line);
            }
        }
    }
}
