#ifndef CF_FRONTEND_DRIVER_H
#define CF_FRONTEND_DRIVER_H

#include <stdbool.h>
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
bool cf_driver_filter_active(void);
bool cf_driver_match(const char *unit, const char *path, const char *symbol);
/* True when a file/unit should be skipped before parsing/checking.  Symbol
 * filters cannot reject a translation unit because symbols live inside it. */
bool cf_driver_unit_filter_rejects(const char *unit, const char *path);
bool cf_driver_trace_active(const char *unit, const char *path);
bool cf_driver_probe_active(const char *unit, const char *path);
void cf_driver_trace_event(const char *stage, const char *unit,
                           const char *path, const char *symbol);
void cf_driver_probe_event(const char *stage, const char *unit,
                           const char *path, const char *detail);
void cf_driver_print_frontend_info(FILE *out);

#endif /* CF_FRONTEND_DRIVER_H */
