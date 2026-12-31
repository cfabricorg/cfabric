#ifndef CF_MICRO_DIAG_H
#define CF_MICRO_DIAG_H

#include <stdarg.h>
#include <stddef.h>
#include <stdbool.h>

/* Shared diagnostic location/source state for the direct-IR frontends.
 * Human output keeps the original cf_die path:line format; JSONL output is
 * opt-in via --diag-format=jsonl. */
typedef enum {
    CF_DIAG_ERROR = 0,
    CF_DIAG_WARNING,
    CF_DIAG_NOTE
} CfDiagSeverity;

typedef struct {
    const char *phase;
    const char *unit;
    const char *symbol;
} CfDiagContext;

typedef struct {
    const char *lang;
    const char *path;
    const char *source;
    const char *original_source;
    const int *line_map;
    int line_map_count;
} CfDiagSourceContext;

void cf_micro_diag_set_source(const char *lang, const char *path,
                              const char *source);
void cf_micro_diag_clear_source(void);
void cf_diag_source_get(CfDiagSourceContext *out);
void cf_diag_source_restore(const CfDiagSourceContext *in);
/* Optional expanded-source line map support (shared by macro/heavily
 * rewritten frontends). Register once per source file, then set_source picks
 * the map automatically by source pointer or path; diagnostics report the
 * mapped original line/source while remaining unchanged when no map exists. */
void cf_diag_source_maps_reset(void);
void cf_diag_register_source_map(const char *path, const char *expanded_source,
                                 const char *original_source,
                                 const int *line_map, int line_map_count);
const char *cf_diag_current_note(void);
/* Opt-in specialization provenance frames attached to subsequent diagnostics. */
void cf_diag_provenance_reset(void);
void cf_diag_provenance_push(const char *kind, const char *detail);
void cf_diag_provenance_pop(void);
size_t cf_diag_provenance_count(void);
const char *cf_diag_provenance_at(size_t index);
void cf_micro_diag_error_at(int line, int column, const char *fmt, ...)
    __attribute__((noreturn));
void cf_micro_diag_v_error_at(int line, int column, const char *fmt,
                              va_list ap) __attribute__((noreturn));

/* Structured context used by both human and JSON diagnostics. Keep the
 * pointed-to strings alive while the context is active. */
void cf_diag_set_context(const char *phase, const char *unit,
                         const char *symbol);
void cf_diag_set_phase(const char *phase);
void cf_diag_clear_context(void);
void cf_diag_context_get(CfDiagContext *out);
void cf_diag_context_restore(const CfDiagContext *in);

/* Scoped source + context helper for frontends. Saves all current diagnostic
 * attribution, installs the supplied language/path/source and phase/unit/symbol
 * (nullable fields retain source defaults where appropriate), and restores the
 * previous attribution on leave. Use this around per-function/TU lowering or
 * codegen work so diagnostics never inherit a stale frontend unit/path. */
typedef struct {
    CfDiagContext context;
    CfDiagSourceContext source;
} CfDiagScope;

void cf_diag_scope_enter(CfDiagScope *scope, const char *lang,
                         const char *path, const char *source,
                         const char *phase, const char *unit,
                         const char *symbol);
void cf_diag_scope_leave(CfDiagScope *scope);

/* Emit a structured diagnostic immediately.  In human mode this is rendered
 * on stderr; in JSONL mode it writes one JSON object per line. */
void cf_diag_emit(CfDiagSeverity severity, const char *phase,
                  const char *unit, const char *symbol, const char *code,
                  const char *path, int line, int column,
                  const char *message, const char *note);
int cf_diag_error_count(void);

/* Called by cf_die just before its normal stderr print.  Returns true when
 * JSONL output already consumed the diagnostic so cf_die suppresses the
 * human line while preserving exit/lib-mode semantics. */
bool cf_diag_on_die(const char *path, int line, const char *formatted);

#endif /* CF_MICRO_DIAG_H */
