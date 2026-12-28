#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <string.h>

/* MicroR (.r / .R) -> C99 translator:
 * Supports: f <- function(a, b) { ... }, x <- expr, for (i in a:b) { ... },
 * if (cond) { ... } else { ... }, while (cond) { ... }, cat(...) / print(...), return(x). */

void micro_r_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    MicroLocals locals;
    locals.count = 0;
    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        if (len == 0 || line[0] == '#') { continue; }

        const char *fn_kw = strstr(line, "<- function(");
        if (fn_kw && fn_kw < line + len) {
            size_t fnlen = (size_t)(fn_kw - line);
            while (fnlen > 0 && isspace((unsigned char)line[fnlen - 1])) fnlen--;
            char fname[64];
            if (fnlen >= sizeof(fname)) fnlen = sizeof(fname) - 1;
            memcpy(fname, line, fnlen);
            fname[fnlen] = '\0';
            locals.count = 0;
            const char *lp = fn_kw + 11;
            const char *rp = memchr(lp + 1, ')', (size_t)(line + len - (lp + 1)));
            mb_printf(out, "%s %s(", (strcmp(fname, "main") == 0) ? "int" : "int64_t", fname);
            if (rp) micro_emit_int_params(out, lp + 1, rp, '\0', &locals);
            mb_puts(out, ") {\n");
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "for ")) {
            const char *in_kw = strstr(line, " in ");
            const char *colon = in_kw ? memchr(in_kw + 4, ':', (size_t)(line + len - (in_kw + 4))) : NULL;
            const char *rp = colon ? memchr(colon + 1, ')', (size_t)(line + len - (colon + 1))) : NULL;
            const char *lp = memchr(line + 4, '(', len - 4);
            if (lp && in_kw && colon && rp) {
                const char *vn = lp + 1;
                size_t vlen = (size_t)(in_kw - vn);
                while (vlen > 0 && isspace((unsigned char)vn[vlen - 1])) vlen--;
                mb_printf(out, "    for (int64_t %.*s = %.*s; %.*s <= %.*s; %.*s++) {\n",
                          (int)vlen, vn, (int)(colon - (in_kw + 4)), in_kw + 4,
                          (int)vlen, vn, (int)(rp - (colon + 1)), colon + 1,
                          (int)vlen, vn);
            }
        } else if ((CF_STR_PREFIX_GT_LIT(line, len, "print(")) || (CF_STR_PREFIX_GT_LIT(line, len, "cat("))) {
            const char *arg = (line[0] == 'p') ? line + 6 : line + 4;
            const char *rp = line + len;
            while (rp > arg && (rp[-1] == ';' || rp[-1] == ')' || isspace((unsigned char)rp[-1]))) rp--;
            mb_printf(out, "    printf(\"%%lld\\n\", (long long)(%.*s));\n", (int)(rp - arg), arg);
        } else {
            const char *arr = strstr(line, "<-");
            if (arr && arr < line + len) {
                size_t vlen = (size_t)(arr - line);
                while (vlen > 0 && isspace((unsigned char)line[vlen - 1])) vlen--;
                bool known = false;
                for (int l = 0; l < locals.count; l++) {
                    if (strlen(locals.names[l]) == vlen && strncmp(locals.names[l], line, vlen) == 0) { known = true; break; }
                }
                mb_puts(out, "    ");
                if (!known && vlen > 0 && vlen < 64) {
                    mb_puts(out, "int64_t ");
                    memcpy(locals.names[locals.count], line, vlen);
                    locals.names[locals.count][vlen] = '\0';
                    locals.count++;
                }
                mb_printf(out, "%.*s = %.*s;\n", (int)vlen, line, (int)(line + len - (arr + 2)), arr + 2);
            } else if (line[len - 1] == '{' || line[len - 1] == '}') {
                mb_printf(out, "    %.*s\n", (int)len, line);
            } else {
                mb_printf(out, "    %.*s;\n", (int)len, line);
            }
        }
    }
}
