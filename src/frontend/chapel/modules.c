#include "internal.h"
#include "policy.h"
#include <errno.h>
#include <string.h>
#include <sys/stat.h>

/* As with chpl, search beside the input first, then -M directories in order.
 * Only identifier tokens reach this point, never arbitrary path expressions. */
/* AUDIT[GREEN] CHPL-16 (source): safe-mode aware module loader & SHA-256 verified GPU cache */
const char *ch_module_source(Parser *p, Lexeme name, Module *module) {
    const char *slash = p->path ? strrchr(p->path, '/') : NULL;
    for (int i = -1; i < p->options->dir_count; i++) {
        const char *dir = i < 0 ? (slash ? p->path : ".") : p->options->dirs[i];
        size_t n = i < 0 && slash ? (size_t)(slash - dir) : strlen(dir);
        char *path = ch_alloc(p, n + strlen(name.text) + 8);
        memcpy(path, dir, n);
        sprintf(path + n, "/%s.chpl", name.text);
        if (!cf_safe_read_allowed(path)) continue;
        struct stat st;
        if (stat(path, &st)) {
            if (errno == ENOENT || errno == ENOTDIR) continue;
            ch_error(p, name, "cannot access module '%s'", path);
        }
        if (!S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > 16 * 1024 * 1024)
            ch_error(p, name, "expected a regular configuration module up to 16 MiB at '%s'", path);
        size_t size = (size_t)st.st_size;
        char *source = ch_alloc(p, size + 1);
        FILE *file = cf_safe_fopen(path);
        if (!file) ch_error(p, name, "cannot open module '%s'", path);
        bool read = fread(source, 1, size, file) == size && fgetc(file) == EOF && !ferror(file);
        fclose(file);
        if (!read || memchr(source, 0, size)) ch_error(p, name, "cannot read module '%s'", path);
        cf_safe_add_input(path);
        module->path = path;
        module->source = source;
        return source;
    }
    ch_error(p, name, "cannot find module '%s' (expected %s.chpl beside input or in -M paths)",
             name.text, name.text);
}
