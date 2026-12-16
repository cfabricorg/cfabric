#include "swift_internal.h"

#include <stdarg.h>

void sw_die(int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cf_micro_diag_v_error_at(line, 0, fmt, ap);
    va_end(ap);
}

void sw_diag_at(int line, int column, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cf_micro_diag_v_error_at(line, column, fmt, ap);
    va_end(ap);
}

void sw_nest_enter(SwiftParser *p, int line) {
    if (++p->nest_depth > SW_MAX_NESTING)
        sw_die(line, "nesting too deep (limit %d)", SW_MAX_NESTING);
}

void sw_nest_leave(SwiftParser *p) {
    if (p->nest_depth > 0) p->nest_depth--;
}
