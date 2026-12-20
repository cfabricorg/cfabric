#ifndef CF_API_INTERNAL_H
#define CF_API_INTERNAL_H

/* Scratch tables are visible to API readers only after a successful build. */
typedef enum { CF_RESULT_NONE, CF_RESULT_JIT, CF_RESULT_LINK } CfResultKind;
extern CfResultKind cf_result_kind;

void cf_link_definition(const char *path, int strong);
int cf_link_strong(uint32_t index);
void cf_link_check_definitions(void);

void cf_link_reset_globals(void);

#endif
