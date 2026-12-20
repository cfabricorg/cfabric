#ifndef CF_API_INTERNAL_H
#define CF_API_INTERNAL_H
#include <stdbool.h>
#include "cfabric.h"

/* Scratch tables are visible to API readers only after a successful build. */
typedef enum { CF_RESULT_NONE, CF_RESULT_JIT, CF_RESULT_LINK } CfResultKind;
typedef struct { uint32_t offset, size; } ResetSpan;
typedef struct {
    CfResultKind kind;
    CfDiagnosticHandler handler;
    void *user;
    CfDiagnosticStage stage;
    const char *path;
    bool reported;
    uint8_t *base;
    int main_off;
    uint32_t code, data, relocs;
    ResetSpan *spans;
    size_t span_count, span_capacity;
} CfLinkResult;
extern CfLinkResult *cf_link_result;
#define cf_result_kind (cf_link_result->kind)

typedef struct CfLinkState CfLinkState;
CfLinkState *cf_new_link_state(void);
CfLinkState *cf_select_link_state(CfLinkState *state);
struct JitUnitData *cf_select_jit_units(struct JitUnitData *units);

void cf_diagnostic_begin(CfDiagnosticStage stage, const char *path);
void cf_diagnostic_report(const char *path, int line, const char *message);
int cf_diagnostic_finish(int rc);
void cf_link_definition(const char *path, int strong);
int cf_link_strong(uint32_t index);
void cf_link_check_definitions(void);

void cf_release_jit_units(void);
void cf_reset_tls(uint8_t *base, size_t size);
void cf_retire_tls(uint8_t *base, size_t size);
void cf_link_reset_globals(void);

#endif
