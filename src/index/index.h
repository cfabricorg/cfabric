#ifndef CF_INDEX_H
#define CF_INDEX_H
#include "frontend/analysis.h"
#include "lsp/json.h"
#include <limits.h>

typedef struct {
    char *root, *metadata;
    Json project;
    char cfpkg[PATH_MAX];
} CfProject;

#undef OVERFLOW
enum RecordKind { DIAGNOSTIC, SYMBOL, OCCURRENCE, OVERFLOW };
typedef struct {
    unsigned line, core, start, end;
    enum RecordKind kind;
    bool definition;
    char path[PATH_MAX], text[1024];
} Record;

void cf_project_init(CfProject *s, const char *argv0);
void cf_project_refresh(CfProject *s);
void cf_project_free(CfProject *s);
CfLanguage cf_project_language(const CfProject *s, const char *path, const char *language);
/* The caller owns the temporary stream of Records. Rewind before reading. */
bool cf_index_source(const CfProject *server, CfLanguage language, const char *path,
                     const char *source, FILE *file);
#endif
