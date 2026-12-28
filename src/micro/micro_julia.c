#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <string.h>

/* MicroJulia (.jl) -> C99 translator:
 * Supports: function f(x::Int64)::Int64 ... end, for i in a:b ... end,
 * while cond ... end, if cond ... elseif cond ... else ... end, println(...). */

void micro_julia_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    MicroLocals locals;
    locals.count = 0;
    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        if (len == 0 || line[0] == '#') { continue; }

        if (CF_STR_PREFIX_GT_LIT(line, len, "function ")) {
            const char *lp = memchr(line + 9, '(', len - 9);
            const char *rp = lp ? memchr(lp, ')', (size_t)(line + len - lp)) : NULL;
            if (lp && rp) {
                char fname[64];
                size_t fnlen = (size_t)(lp - (line + 9));
                if (fnlen >= sizeof(fname)) fnlen = sizeof(fname) - 1;
                memcpy(fname, line + 9, fnlen);
                fname[fnlen] = '\0';
                locals.count = 0;
                mb_printf(out, "%s %s(", (strcmp(fname, "main") == 0) ? "int" : "int64_t", fname);
                micro_emit_int_params(out, lp + 1, rp, '\0', &locals);
                mb_puts(out, ") {\n");
            }
        } else if (CF_STR_EQ_LIT(line, len, "end")) {
            mb_puts(out, "}\n");
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "for ")) {
            const char *in_kw = strstr(line, " in ");
            const char *colon = in_kw ? memchr(in_kw + 4, ':', (size_t)(line + len - (in_kw + 4))) : NULL;
            if (in_kw && colon) {
                const char *vn = line + 4;
                size_t vlen = (size_t)(in_kw - vn);
                while (vlen > 0 && isspace((unsigned char)vn[vlen - 1])) vlen--;
                mb_printf(out, "    for (int64_t %.*s = %.*s; %.*s <= %.*s; %.*s++) {\n",
                          (int)vlen, vn, (int)(colon - (in_kw + 4)), in_kw + 4,
                          (int)vlen, vn, (int)(line + len - (colon + 1)), colon + 1,
                          (int)vlen, vn);
            }
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "if ")) {
            mb_printf(out, "    if (%.*s) {\n", (int)(len - 3), line + 3);
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "elseif ")) {
            mb_printf(out, "    } else if (%.*s) {\n", (int)(len - 7), line + 7);
        } else if (CF_STR_EQ_LIT(line, len, "else")) {
            mb_puts(out, "    } else {\n");
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "while ")) {
            mb_printf(out, "    while (%.*s) {\n", (int)(len - 6), line + 6);
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "println(") && line[len - 1] == ')') {
            mb_printf(out, "    printf(\"%%lld\\n\", (long long)(%.*s));\n", (int)(len - 9), line + 8);
        } else {
            const char *eq = memchr(line, '=', len);
            if (eq && eq > line && eq[1] != '=' && eq[-1] != '!' && eq[-1] != '<' && eq[-1] != '>' && eq[-1] != '+' && eq[-1] != '-') {
                size_t vlen = (size_t)(eq - line);
                while (vlen > 0 && isspace((unsigned char)line[vlen - 1])) vlen--;
                bool known = false;
                for (int l = 0; l < locals.count; l++) {
                    if (strlen(locals.names[l]) == vlen && strncmp(locals.names[l], line, vlen) == 0) { known = true; break; }
                }
                if (!known && vlen > 0 && vlen < 64) {
                    mb_puts(out, "    int64_t ");
                    memcpy(locals.names[locals.count], line, vlen);
                    locals.names[locals.count][vlen] = '\0';
                    locals.count++;
                } else {
                    mb_puts(out, "    ");
                }
                mb_printf(out, "%.*s;\n", (int)len, line);
            } else {
                mb_printf(out, "    %.*s;\n", (int)len, line);
            }
        }
    }
}
