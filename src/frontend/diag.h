#ifndef CF_MICRO_DIAG_H
#define CF_MICRO_DIAG_H

#include <stdarg.h>
#include <stdbool.h>

/* Shared diagnostic location/source state for the direct-IR micro frontends.
 * The CLI prints one diagnostic through cf_die (preserving path:line prefix
 * and lib-mode longjmp); this module adds the language prefix and an optional
 * source line + caret excerpt. */
void cf_micro_diag_set_source(const char *lang, const char *path,
                              const char *source);
void cf_micro_diag_clear_source(void);
void cf_micro_diag_error_at(int line, int column, const char *fmt, ...);
void cf_micro_diag_v_error_at(int line, int column, const char *fmt,
                              va_list ap);
void cf_micro_diag_set_suppress(bool suppress);
bool cf_micro_diag_get_suppress(void);

#endif /* CF_MICRO_DIAG_H */
