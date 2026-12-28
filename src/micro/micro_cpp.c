#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <string.h>

/* MicroC++ (.cpp / .cc / .cxx) -> C99 translator:
 * Supports: #include <iostream> / using namespace std; stripping,
 * auto -> int64_t, constexpr -> const, std::cout << expr << std::endl; -> printf,
 * standard C99 control flow & functions. */

void micro_cpp_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        char lbuf[1024];
        size_t clen = len < sizeof(lbuf) - 1 ? len : sizeof(lbuf) - 1;
        memcpy(lbuf, line, clen);
        lbuf[clen] = '\0';

        if (len == 0 || CF_CSTR_PREFIX(lbuf, "#include <iostream>") ||
            CF_CSTR_PREFIX(lbuf, "using namespace ")) {
            continue;
        }
        if (CF_STR_PREFIX_GT_LIT(lbuf, len, "auto ")) {
            mb_printf(out, "    long long %.*s\n", (int)(len - 5), line + 5);
        } else if (CF_STR_PREFIX_GT_LIT(lbuf, len, "constexpr ")) {
            mb_printf(out, "    const %.*s\n", (int)(len - 10), line + 10);
        } else if (strstr(lbuf, "cout") && strstr(lbuf, "<<")) {
            const char *s1 = strstr(lbuf, "<<");
            if (s1) {
                s1 += 2;
                while (*s1 && isspace((unsigned char)*s1)) s1++;
                const char *s2 = strstr(s1, "<<");
                const char *endp = s2 ? s2 : (lbuf + clen);
                while (endp > s1 && (endp[-1] == ';' || isspace((unsigned char)endp[-1]))) endp--;
                mb_printf(out, "    printf(\"%%lld\\n\", (long long)(%.*s));\n", (int)(endp - s1), s1);
            }
        } else {
            mb_printf(out, "%.*s\n", (int)len, line);
        }
    }
}
