#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <string.h>

/* MicroC# (.cs) -> C99 translator:
 * Supports: using ...;, namespace/class stripping, static int/void Main(...) -> int main(void),
 * var -> int64_t, Console.WriteLine(...) -> printf, for/while/if/else/return. */

void micro_csharp_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    int brace_depth = 0;
    int skip_depths[16];
    int nskip = 0;
    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        if (len == 0 || CF_CSTR_PREFIX(line, "using ")) {
            continue;
        }
        if ((strstr(line, "namespace ") || strstr(line, "class ")) && memchr(line, '{', len)) {
            if (nskip < 16) skip_depths[nskip++] = brace_depth;
            brace_depth++;
            continue;
        }
        if (len == 1 && line[0] == '}') {
            brace_depth--;
            if (nskip > 0 && skip_depths[nskip - 1] == brace_depth) {
                nskip--;
                continue;
            }
            mb_puts(out, "}\n");
            continue;
        }
        for (size_t k = 0; k < len; k++) {
            if (line[k] == '{') brace_depth++;
            else if (line[k] == '}') brace_depth--;
        }

        if (strstr(line, "Main(")) {
            mb_puts(out, "int main(void) {\n");
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "Console.WriteLine(")) {
            const char *rp = line + len;
            while (rp > line + 18 && (rp[-1] == ';' || rp[-1] == ')' || isspace((unsigned char)rp[-1]))) rp--;
            mb_printf(out, "    printf(\"%%lld\\n\", (long long)(%.*s));\n", (int)(rp - (line + 18)), line + 18);
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "var ")) {
            mb_printf(out, "    int64_t %.*s\n", (int)(len - 4), line + 4);
        } else {
            const char *s = line;
            size_t slen = len;
            if (CF_STR_PREFIX_GT_LIT(s, slen, "public ")) { s += 7; slen -= 7; }
            if (CF_STR_PREFIX_GT_LIT(s, slen, "private ")) { s += 8; slen -= 8; }
            if (CF_STR_PREFIX_GT_LIT(s, slen, "static ")) { s += 7; slen -= 7; }
            mb_printf(out, "    %.*s\n", (int)slen, s);
        }
    }
}
