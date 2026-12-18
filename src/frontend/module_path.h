#ifndef CF_MODULE_PATH_H
#define CF_MODULE_PATH_H

#include <stddef.h>

/* Shared compile-time module path/loading helpers for frontends with
 * file-based imports.  Caller frees every returned string. */

char *cf_module_path_normalize(const char *path);
char *cf_module_path_join(const char *importer, const char *module);
char *cf_module_resolve(const char *importer, const char *module);
char *cf_module_name_from_path(const char *path);
char *cf_module_file_path(const char *module_name);
char *cf_module_read_file(const char *module_name, size_t *out_len);

#endif
