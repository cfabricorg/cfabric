#include "micro_common.h"
#include <ctype.h>
#include <string.h>

/* MicroJava (.java) -> C99 translator:
 * Supports: public class X { ... }, public static int main(String[] args),
 * static methods, int/long/boolean/float/double, for/while/if/else/return,
 * System.out.println for string literals and integers. */

static bool emit_println(CfStr line, MicroBuf *out) {
    const CfStr println = CF_STR_LIT("System.out.println(");
    if (!cf_str_eq(cf_str_clip(line, println.len), println)) return false;

    const char *arg = line.ptr + println.len;
    const char *end = line.ptr + line.len;
    if (end > arg && end[-1] == ';') end--;
    while (end > arg && isspace((unsigned char)end[-1])) end--;
    if (end == arg || end[-1] != ')') return false;
    end--;
    while (arg < end && isspace((unsigned char)*arg)) arg++;
    while (end > arg && isspace((unsigned char)end[-1])) end--;

    if (arg == end) {
        mb_puts(out, "    printf(\"\\n\");\n");
    } else if (*arg == '"' && end[-1] == '"') {
        mb_printf(out, "    printf(\"%%s\\n\", %.*s);\n", (int)(end - arg), arg);
    } else {
        mb_printf(out, "    printf(\"%%lld\\n\", (long long)(%.*s));\n", (int)(end - arg), arg);
    }
    return true;
}

void micro_java_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    int brace_depth = 0;
    int class_depth = -1;
    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        /* Handle println before counting braces that may be literal text. */
        if (len == 0 || emit_println(text, out)) continue;

        const char *class_kw = strstr(line, "class ");
        if (class_kw && class_kw < line + len && memchr(line, '{', len)) {
            class_depth = brace_depth;
            brace_depth++;
            continue;
        }
        if (len == 1 && line[0] == '}') {
            brace_depth--;
            if (brace_depth == class_depth) {
                class_depth = -1;
                continue;
            }
            mb_puts(out, "}\n");
            continue;
        }
        for (size_t k = 0; k < len; k++) {
            if (line[k] == '{') brace_depth++;
            else if (line[k] == '}') brace_depth--;
        }

        const char *main_sig = strstr(line, "main(String");
        if (main_sig && main_sig < line + len) {
            mb_puts(out, "int main(void) {\n");
        } else {
            /* Strip leading public / private / static */
            const char *s = line;
            size_t slen = len;
            if (slen > 7 && strncmp(s, "public ", 7) == 0) { s += 7; slen -= 7; }
            if (slen > 8 && strncmp(s, "private ", 8) == 0) { s += 8; slen -= 8; }
            if (slen > 7 && strncmp(s, "static ", 7) == 0) { s += 7; slen -= 7; }
            mb_printf(out, "    %.*s\n", (int)slen, s);
        }
    }
}
