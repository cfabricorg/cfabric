#ifndef CFPKG_IMPORT_REQUIREMENTS_H
#define CFPKG_IMPORT_REQUIREMENTS_H

#include <stddef.h>

typedef struct {
    char *name;       /* original package name from requirements.txt */
    char *mod_name;   /* normalized Python module name (lowercase, '-' -> '_') */
    char *version;    /* pinned version if '==ver', else NULL */
} CfPkgReq;

/* Parses standard pip requirements.txt text. Skips blank lines, '#' comments
 * (including inline comments), and option lines starting with '-'.
 * Caller frees via cfpkg_reqs_free(). Returns 0 on success, -1 on error. */
int cfpkg_parse_requirements(const char *text, CfPkgReq **out, size_t *out_count,
                             char *error, size_t error_size);

void cfpkg_reqs_free(CfPkgReq *reqs, size_t count);

int cfpkg_cmd_import_requirements(int argc, char **argv);

#endif
