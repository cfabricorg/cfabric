#include "diag.h"
#include "cfabric_ir.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static const char *s_diag_lang;
static const char *s_diag_source;
static bool s_diag_suppress;

void cf_micro_diag_set_suppress(bool suppress) {
    s_diag_suppress = suppress;
}

bool cf_micro_diag_get_suppress(void) {
    return s_diag_suppress;
}

void cf_micro_diag_set_source(const char *lang, const char *path,
                              const char *source) {
    s_diag_lang = lang;
    s_diag_source = source;
    if (path) g_cf.diagnostic_file = path;
}

void cf_micro_diag_clear_source(void) {
    s_diag_lang = NULL;
    s_diag_source = NULL;
}

/* Append the offending source line and, when a column is known, a caret. The
 * one-line error still goes through cf_die so path:line, stderr output and
 * lib-mode failure semantics stay identical to every other compiler error. */
static size_t diag_append_excerpt(char *buf, size_t cap, size_t used,
                                  int line, int column) {
    if (!s_diag_source || line <= 0 || used + 8 >= cap) return used;
    const char *p = s_diag_source;
    int cur = 1;
    while (cur < line && *p) {
        if (*p == '\n') cur++;
        p++;
    }
    if (cur != line) return used;
    const char *end = p;
    while (*end && *end != '\n' && *end != '\r') end++;
    size_t len = (size_t)(end - p);
    if (len > 160) len = 160;
    if (used + len + 8 < cap) {
        used += (size_t)snprintf(buf + used, cap - used, "\n    ");
        if (used < cap) {
            size_t room = cap - used - 1;
            size_t take = len < room ? len : room;
            memcpy(buf + used, p, take);
            used += take;
            buf[used] = '\0';
        }
    }
    if (column > 0 && used + 8 < cap) {
        size_t col = (size_t)(column - 1);
        if (col > len) col = len;
        used += (size_t)snprintf(buf + used, cap - used, "\n    ");
        while (col-- > 0 && used + 2 < cap) buf[used++] = ' ';
        if (used + 2 < cap) {
            buf[used++] = '^';
            buf[used] = '\0';
        }
    }
    return used;
}

void cf_micro_diag_v_error_at(int line, int column, const char *fmt,
                              va_list ap) {
    if (s_diag_suppress) return;
    char buf[1024];
    size_t used = 0;
    if (s_diag_lang && *s_diag_lang) {
        int n = snprintf(buf, sizeof(buf), "%s: ", s_diag_lang);
        if (n > 0) used = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
    }
    if (used < sizeof(buf) - 1) {
        int n = vsnprintf(buf + used, sizeof(buf) - used, fmt, ap);
        if (n > 0) used += (size_t)n;
        if (used >= sizeof(buf)) used = sizeof(buf) - 1;
    }
    used = diag_append_excerpt(buf, sizeof(buf), used, line, column);
    cf_die(line, "%s", buf);
}

void cf_micro_diag_error_at(int line, int column, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cf_micro_diag_v_error_at(line, column, fmt, ap);
    va_end(ap);
}
