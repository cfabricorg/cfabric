#include "micro_common.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* MicroForth (.fs / .fth) -> C99 translator:
 * Stack-based RPN compiled to a fixed 64-entry data stack in C99:
 * Supports: : WORD ... ;, integer literals, + - * / MOD, DUP DROP SWAP OVER,
 * = < >, IF ... ELSE ... THEN, . (print top of stack), MAIN word. */

void micro_forth_to_c(const char *src, MicroBuf *out) {
    mb_emit_prelude(out);
    mb_puts(out, "static int64_t _stk[32] = {0};\nstatic int _sp = 0;\n"
                 "#define PUSH(v) (_stk[_sp++] = (v))\n"
                 "#define POP()   (_stk[--_sp])\n\n");

    const char *p = src;
    bool in_word = false;
    char cur_word[64] = {0};

    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        if (*p == '\\') { while (*p && *p != '\n') p++; continue; }
        if (*p == '(')  { while (*p && *p != ')') p++; if (*p == ')') p++; continue; }

        if (micro_debug_lines) micro_debug_at(p);
        const char *tok = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        size_t len = (size_t)(p - tok);

        if (len == 1 && tok[0] == ':') {
            while (*p && isspace((unsigned char)*p)) p++;
            const char *wn = p;
            while (*p && !isspace((unsigned char)*p)) p++;
            size_t wl = (size_t)(p - wn);
            if (wl >= sizeof(cur_word)) wl = sizeof(cur_word) - 1;
            memcpy(cur_word, wn, wl);
            cur_word[wl] = '\0';
            for (size_t k = 0; k < wl; k++) cur_word[k] = (char)tolower((unsigned char)cur_word[k]);
            if (strcmp(cur_word, "main") == 0) mb_puts(out, "int main(void) {\n");
            else mb_printf(out, "static void f_%s(void) {\n", cur_word);
            in_word = true;
        } else if (len == 1 && tok[0] == ';') {
            if (in_word) {
                if (strcmp(cur_word, "main") == 0) mb_puts(out, "    return 0;\n");
                mb_puts(out, "}\n\n");
                in_word = false;
            }
        } else if (in_word) {
            char w[64];
            size_t wl = len < 63 ? len : 63;
            memcpy(w, tok, wl); w[wl] = '\0';
            for (size_t k = 0; k < wl; k++) w[k] = (char)toupper((unsigned char)w[k]);

            char *endp = NULL;
            long long val = strtoll(tok, &endp, 0);
            if (endp == tok + len) {
                mb_printf(out, "    PUSH(%lldLL);\n", val);
            } else if (strcmp(w, "+") == 0) {
                mb_puts(out, "    { int64_t b = POP(); int64_t a = POP(); PUSH(a + b); }\n");
            } else if (strcmp(w, "-") == 0) {
                mb_puts(out, "    { int64_t b = POP(); int64_t a = POP(); PUSH(a - b); }\n");
            } else if (strcmp(w, "*") == 0) {
                mb_puts(out, "    { int64_t b = POP(); int64_t a = POP(); PUSH(a * b); }\n");
            } else if (strcmp(w, "/") == 0) {
                mb_puts(out, "    { int64_t b = POP(); int64_t a = POP(); PUSH(a / b); }\n");
            } else if (strcmp(w, "MOD") == 0) {
                mb_puts(out, "    { int64_t b = POP(); int64_t a = POP(); PUSH(a % b); }\n");
            } else if (strcmp(w, "DUP") == 0) {
                mb_puts(out, "    { int64_t a = _stk[_sp - 1]; PUSH(a); }\n");
            } else if (strcmp(w, "DROP") == 0) {
                mb_puts(out, "    (void)POP();\n");
            } else if (strcmp(w, "SWAP") == 0) {
                mb_puts(out, "    { int64_t b = POP(); int64_t a = POP(); PUSH(b); PUSH(a); }\n");
            } else if (strcmp(w, "OVER") == 0) {
                mb_puts(out, "    { int64_t a = _stk[_sp - 2]; PUSH(a); }\n");
            } else if (strcmp(w, "=") == 0) {
                mb_puts(out, "    { int64_t b = POP(); int64_t a = POP(); PUSH(a == b ? -1 : 0); }\n");
            } else if (strcmp(w, "<") == 0) {
                mb_puts(out, "    { int64_t b = POP(); int64_t a = POP(); PUSH(a < b ? -1 : 0); }\n");
            } else if (strcmp(w, ">") == 0) {
                mb_puts(out, "    { int64_t b = POP(); int64_t a = POP(); PUSH(a > b ? -1 : 0); }\n");
            } else if (strcmp(w, "IF") == 0) {
                mb_puts(out, "    if (POP() != 0) {\n");
            } else if (strcmp(w, "ELSE") == 0) {
                mb_puts(out, "    } else {\n");
            } else if (strcmp(w, "THEN") == 0) {
                mb_puts(out, "    }\n");
            } else if (strcmp(w, ".") == 0) {
                mb_puts(out, "    printf(\"%lld\\n\", (long long)POP());\n");
            } else {
                for (size_t k = 0; k < wl; k++) w[k] = (char)tolower((unsigned char)w[k]);
                mb_printf(out, "    f_%s();\n", w);
            }
        }
    }
}
