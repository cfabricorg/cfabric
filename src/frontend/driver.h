#ifndef CF_FRONTEND_DRIVER_H
#define CF_FRONTEND_DRIVER_H

#include <stdarg.h>
#include <stdbool.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>

/* Shared frontend execution stages.  Frontends use these only at real
 * pipeline boundaries; a frontend advertises the stages it can stop after. */
typedef enum {
    CF_STAGE_PARSE = 0,
    CF_STAGE_RESOLVE,
    CF_STAGE_CHECK,
    CF_STAGE_LOWER,
    CF_STAGE_CODEGEN,
    CF_STAGE_EMIT
} CfStage;

typedef enum {
    CF_DIAG_FORMAT_HUMAN = 0,
    CF_DIAG_FORMAT_JSONL
} CfDiagFormat;

/* Reusable semantic-check recovery frame. A frontend installs one frame at an
 * independent declaration/function boundary, emits through its normal error
 * path, and lets cf_recovery_try_error() emit + longjmp while the budget and
 * --recover-check allow it. On budget exhaustion it returns false so the caller
 * can fall through to its normal fatal diagnostic path. */
typedef struct CfRecoveryFrame {
    jmp_buf env;
    struct CfRecoveryFrame *prev;
    bool armed;
} CfRecoveryFrame;

typedef struct {
    bool check_only;
    bool has_stop_after;
    CfStage stop_after;
    CfDiagFormat diag_format;
    const char *filter_file;
    const char *filter_unit;
    const char *filter_symbol;
    int max_errors;
    bool recover_check;
    const char *trace_unit;
    const char *probe_unit;
    const char *probe_file;
    bool trace_resolution;
    bool virtual_check;
    bool virtual_deps_full;
    bool timing;
    const char *probes[64];
    size_t probe_count;
} CfDriverOptions;

/* Process-wide options for the current frontend invocation. Defaults are
 * human diagnostics and no early stop, so normal compilation is unchanged. */
CfDriverOptions *cf_driver_options(void);

bool cf_driver_parse_stage(const char *name, CfStage *out);
const char *cf_driver_stage_name(CfStage stage);
bool cf_driver_parse_diag_format(const char *name, CfDiagFormat *out);

/* Parse one frontend-development option. Returns true when argv[*index] was
 * consumed (including an option's separate value argument). */
bool cf_driver_parse_option(int argc, char **argv, int *index);

bool cf_driver_check_only(void);
bool cf_driver_has_stop_after(void);
bool cf_driver_effective_stop_stage(CfStage *out);
/* True when the pipeline should stop after `stage`.  For --check-only the
 * effective stop stage is CF_STAGE_CHECK (semantic checking, before lowering). */
bool cf_driver_should_stop(CfStage stage);
bool cf_driver_json_diag(void);
bool cf_driver_recover_check(void);
int cf_driver_max_errors(void);
bool cf_recovery_budget_exhausted(void);
bool cf_recovery_begin(CfRecoveryFrame *frame);
void cf_recovery_end(CfRecoveryFrame *frame);
/* Returns false when recovery is unavailable or the error budget is exhausted;
 * otherwise emits the diagnostic through cf_diag_emit and longjmps to the
 * active frame (never returns true to the caller). */
bool cf_recovery_try_error(int line, int column, const char *fmt, va_list ap);
bool cf_driver_filter_active(void);
bool cf_driver_match(const char *unit, const char *path, const char *symbol);
/* True when a file/unit should be skipped before parsing/checking.  Symbol
 * filters cannot reject a translation unit because symbols live inside it. */
bool cf_driver_unit_filter_rejects(const char *unit, const char *path);
bool cf_driver_virtual_check(void);
bool cf_driver_virtual_deps_full(void);
bool cf_driver_timing(void);
size_t cf_driver_probe_count(void);
const char *cf_driver_probe_at(size_t index);
bool cf_driver_trace_active(const char *unit, const char *path);
bool cf_driver_probe_active(const char *unit, const char *path);
void cf_driver_trace_event(const char *stage, const char *unit,
                           const char *path, const char *symbol);
void cf_driver_probe_event(const char *stage, const char *unit,
                           const char *path, const char *detail);
/* Focused resolution tracing (method/function/associated-item/field lookup,
 * generic-impl activation, and builtin fallbacks). Opt-in via
 * --trace-resolution or CF_TRACE_RESOLUTION=1; a case-sensitive
 * CF_TRACE_RESOLUTION_MATCH=<substr> narrows output by matching symbol,
 * receiver, or detail. Emits one line to stderr:
 *   cfabric: resolve lang=<lang> kind=<kind> phase=<phase>
 *     symbol=<symbol> receiver=<receiver> decision=<decision> detail=<detail>
 * Callers should pass stable NUL-terminated copies of sliced names and gate
 * high-frequency call sites on cf_driver_trace_resolution_enabled(...). */
bool cf_driver_trace_resolution_enabled(const char *symbol,
                                        const char *receiver,
                                        const char *detail);
void cf_driver_trace_resolution(const char *lang, const char *kind,
                                const char *phase, const char *symbol,
                                const char *receiver, const char *decision,
                                const char *detail);
void cf_driver_print_frontend_info(FILE *out);

#endif /* CF_FRONTEND_DRIVER_H */
