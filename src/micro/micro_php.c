#include "micro_common.h"
#include "cf_str.h"
#include <ctype.h>
#include <string.h>

/* MicroPHP (.php) -> C99 translator:
 * Supports: <?php, ?>, function f($a, $b) {, $var = expr;,
 * echo expr . "\n"; / echo expr;, for/while/if/else/return. */

static void php_emit_expr(MicroBuf *out, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '$') continue; /* strip $ sigil */
        mb_putc(out, s[i]);
    }
}

void micro_php_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    MicroLocals locals;
    locals.count = 0;
    const char *p = src;
    while (*p) {
        CfStr text = micro_next_trimmed_line(&p);
        const char *line = text.ptr;
        size_t len = text.len;

        if (len == 0 || CF_CSTR_PREFIX(line, "<?php") || CF_CSTR_PREFIX(line, "?>")) {
            continue;
        }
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
                locals.count = 0;
                micro_emit_int_params(out, lp + 1, rp, '$', &locals);
                mb_puts(out, ") {\n");
            }
        } else if (CF_STR_PREFIX_GT_LIT(line, len, "echo ")) {
            const char *expr = line + 5;
            size_t elen = len - 5;
            if (elen > 0 && expr[elen - 1] == ';') elen--;
            mb_puts(out, "    printf(\"%lld\\n\", (long long)(");
            php_emit_expr(out, expr, elen);
            mb_puts(out, "));\n");
        } else if (line[0] == '$') {
            const char *vn = line + 1;
            const char *ve = vn;
            while (ve < line + len && (isalnum((unsigned char)*ve) || *ve == '_')) ve++;
            size_t vlen = (size_t)(ve - vn);
            bool known = false;
            for (int l = 0; l < locals.count; l++) {
                if (strlen(locals.names[l]) == vlen && strncmp(locals.names[l], vn, vlen) == 0) { known = true; break; }
            }
            const char *eq = memchr(ve, '=', (size_t)(line + len - ve));
            mb_puts(out, "    ");
            if (!known && eq && eq[1] != '=') {
                mb_puts(out, "int64_t ");
                if (locals.count < 128 && vlen < 64) {
                    memcpy(locals.names[locals.count], vn, vlen);
                    locals.names[locals.count][vlen] = '\0';
                    locals.count++;
                }
            }
            php_emit_expr(out, line, len);
            mb_puts(out, "\n");
        } else {
            mb_puts(out, "    ");
            php_emit_expr(out, line, len);
            mb_puts(out, "\n");
        }
    }
}
