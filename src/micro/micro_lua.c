#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <string.h>

/* MicroLua (.lua) -> C99 translator:
 * Supports: [local] function f(a, b) ... end, local x = expr,
 * for i = a, b do ... end, if cond then ... elseif cond then ... else ... end,
 * while cond do ... end, print(...), return. */

void micro_lua_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        if (len == 0 || (len >= 2 && line[0] == '-' && line[1] == '-')) {
            continue;
        }
        const char *fkw = line;
        size_t flen = len;
        if (CF_STR_PREFIX_GT_LIT(fkw, flen, "local ") && strncmp(fkw + 6, "function ", 9) == 0) {
            fkw += 6; flen -= 6;
        }
        if (CF_STR_PREFIX_GT_LIT(fkw, flen, "function ")) {
            const char *lp = memchr(fkw + 9, '(', flen - 9);
            const char *rp = lp ? memchr(lp, ')', (size_t)(fkw + flen - lp)) : NULL;
            if (lp && rp) {
                char fname[64];
                size_t fnlen = (size_t)(lp - (fkw + 9));
                if (fnlen >= sizeof(fname)) fnlen = sizeof(fname) - 1;
                memcpy(fname, fkw + 9, fnlen);
                fname[fnlen] = '\0';
                mb_printf(out, "%s %s(", (strcmp(fname, "main") == 0) ? "int" : "int64_t", fname);
                micro_emit_int_params(out, lp + 1, rp, '\0', NULL);
                mb_puts(out, ") {\n");
            }
        } else if (CF_STR_EQ_LIT(line, len, "end")) {
            mb_puts(out, "}\n");
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "local ")) {
            mb_printf(out, "    int64_t %.*s;\n", (int)(len - 6), line + 6);
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "for ")) {
            const char *eq = memchr(line + 4, '=', len - 4);
            const char *comma = eq ? memchr(eq + 1, ',', (size_t)(line + len - (eq + 1))) : NULL;
            const char *do_kw = comma ? strstr(comma, " do") : NULL;
            if (eq && comma && do_kw) {
                const char *vn = line + 4;
                size_t vlen = (size_t)(eq - vn);
                while (vlen > 0 && isspace((unsigned char)vn[vlen - 1])) vlen--;
                mb_printf(out, "    for (int64_t %.*s = %.*s; %.*s <= %.*s; %.*s++) {\n",
                          (int)vlen, vn, (int)(comma - (eq + 1)), eq + 1,
                          (int)vlen, vn, (int)(do_kw - (comma + 1)), comma + 1,
                          (int)vlen, vn);
            }
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "if ")) {
            const char *th = strstr(line, " then");
            if (th) mb_printf(out, "    if (%.*s) {\n", (int)(th - (line + 3)), line + 3);
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "elseif ")) {
            const char *th = strstr(line, " then");
            if (th) mb_printf(out, "    } else if (%.*s) {\n", (int)(th - (line + 7)), line + 7);
        } else if (CF_STR_EQ_LIT(line, len, "else")) {
            mb_puts(out, "    } else {\n");
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "while ")) {
            const char *do_kw = strstr(line, " do");
            if (do_kw) mb_printf(out, "    while (%.*s) {\n", (int)(do_kw - (line + 6)), line + 6);
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "print(") && line[len - 1] == ')') {
            mb_printf(out, "    printf(\"%%lld\\n\", (long long)(%.*s));\n", (int)(len - 7), line + 6);
        } else {
            mb_printf(out, "    %.*s;\n", (int)len, line);
        }
    }
}
