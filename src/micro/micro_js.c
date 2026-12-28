#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <string.h>

/* MicroJS (.js / .ts) -> C99 translator:
 * Supports: function name(a, b) {, let/const/var x = expr;, new Int32Array(N),
 * for/while/if/else, console.log(...), return. */

void micro_js_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        if (len == 0) { continue; }

        if (CF_STR_PREFIX_GT_LIT(line, len, "function ")) {
            const char *lp = memchr(line + 9, '(', len - 9);
            const char *rp = lp ? memchr(lp, ')', (size_t)(line + len - lp)) : NULL;
            if (lp && rp) {
                char fname[64];
                size_t fnlen = (size_t)(lp - (line + 9));
                if (fnlen >= sizeof(fname)) fnlen = sizeof(fname) - 1;
                memcpy(fname, line + 9, fnlen);
                fname[fnlen] = '\0';
                mb_printf(out, "%s %s(", (strcmp(fname, "main") == 0) ? "int" : "int64_t", fname);
                micro_emit_int_params(out, lp + 1, rp, '\0', NULL);
                mb_puts(out, ") {\n");
            }
        } else if ((CF_STR_PREFIX_GT_LIT(line, len, "let ")) ||
                   (CF_STR_PREFIX_GT_LIT(line, len, "const ")) ||
                   (CF_STR_PREFIX_GT_LIT(line, len, "var "))) {
            const char *rest = line + ((line[0] == 'c') ? 6 : 4);
            const char *arr = strstr(rest, "new Int32Array(");
            const char *eq = memchr(rest, '=', (size_t)(line + len - rest));
            if (arr && eq && eq < arr) {
                size_t vlen = (size_t)(eq - rest);
                while (vlen > 0 && isspace((unsigned char)rest[vlen - 1])) vlen--;
                const char *sz = arr + 15;
                const char *rp = memchr(sz, ')', (size_t)(line + len - sz));
                if (rp) mb_printf(out, "    int32_t %.*s[%.*s] = {0};\n", (int)vlen, rest, (int)(rp - sz), sz);
            } else {
                mb_printf(out, "    int64_t %.*s%s\n", (int)(line + len - rest), rest, (line[len - 1] == ';') ? "" : ";");
            }
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "for (let ")) {
            mb_printf(out, "    for (int64_t %.*s\n", (int)(len - 9), line + 9);
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "console.log(")) {
            const char *rp = line + len;
            while (rp > line && (rp[-1] == ';' || rp[-1] == ')' || isspace((unsigned char)rp[-1]))) rp--;
            mb_printf(out, "    printf(\"%%lld\\n\", (long long)(%.*s));\n", (int)(rp - (line + 12)), line + 12);
        } else {
            mb_printf(out, "    %.*s\n", (int)len, line);
        }
    }
}
