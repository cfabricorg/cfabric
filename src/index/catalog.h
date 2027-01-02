#ifndef CF_CATALOG_H
#define CF_CATALOG_H
#include "index.h"

typedef struct Symbol {
    char *name, *owner, *signature, *comment, *pod;
    unsigned heading;
    const char *kind;
    unsigned line;
    struct Symbol *next;
} Symbol;

typedef struct Module {
    char *package, *version, *path, *source;
    const char *language, *analysis;
    Symbol *symbols;
    struct Module *next;
} Module;

Module *cf_catalog(CfProject *project, bool dependencies, FILE *files, bool outline_only, bool recursive);
void cf_catalog_free(Module *modules);
char *cf_catalog_read(const char *path);
#endif
