/* Shared CFabric module path resolution and loading helpers. */
#include "frontend/module_path.h"
#include "policy.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *cf_mod_strdup(const char *s) {
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n + 1);
    return p;
}

char *cf_module_path_normalize(const char *path) {
    size_t len = strlen(path);
    int absolute = len > 0 && path[0] == '/';
    char *copy = cf_mod_strdup(path);
    if (!copy) return NULL;
    char **parts = (char **)malloc((len / 2 + 2) * sizeof(char *));
    if (!parts) { free(copy); return NULL; }
    int nparts = 0;
    char *p = copy;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        if (*p) *p++ = '\0';
        if (strcmp(start, ".") == 0) continue;
        if (strcmp(start, "..") == 0) {
            if (nparts > 0 && strcmp(parts[nparts - 1], "..") != 0) { nparts--; continue; }
            if (absolute) continue;
        }
        parts[nparts++] = start;
    }
    size_t outlen = absolute ? 1u : 0u;
    for (int i = 0; i < nparts; i++) outlen += strlen(parts[i]) + (i ? 1u : 0u);
    if (outlen == 0) outlen = 1;
    char *out = (char *)malloc(outlen + 1);
    if (!out) { free(parts); free(copy); return NULL; }
    char *w = out;
    if (absolute) *w++ = '/';
    for (int i = 0; i < nparts; i++) {
        if (i) *w++ = '/';
        size_t n = strlen(parts[i]);
        memcpy(w, parts[i], n);
        w += n;
    }
    if (w == out) *w++ = '.';
    *w = '\0';
    free(parts);
    free(copy);
    return out;
}

char *cf_module_path_join(const char *importer, const char *module) {
    size_t mlen = strlen(module);
    const char *slash = NULL;
    for (const char *p = importer; *p; p++) {
        if (*p == '/') slash = p;
    }
    size_t dlen = slash ? (size_t)(slash - importer) : 0u;
    if (dlen == 0) dlen = 1;
    char *joined = (char *)malloc(dlen + 1 + mlen + 1);
    if (!joined) return NULL;
    if (slash) memcpy(joined, importer, dlen);
    else joined[0] = '.';
    joined[dlen] = '/';
    memcpy(joined + dlen + 1, module, mlen + 1);
    char *normalized = cf_module_path_normalize(joined);
    free(joined);
    return normalized;
}

char *cf_module_resolve(const char *importer, const char *module) {
    if (module[0] == '/') return cf_module_path_normalize(module);
    int relative = module[0] == '.' &&
                   (module[1] == '/' ||
                    (module[1] == '.' && module[2] == '/'));
    if (!relative) {
        if (!importer || !strchr(importer, '/')) return cf_mod_strdup(module);
    }
    char *joined = cf_module_path_join(importer, module);
    if (!joined) return NULL;
    if (joined[0] == '/' || joined[0] == '.') return joined;
    size_t n = strlen(joined);
    char *prefixed = (char *)malloc(n + 3);
    if (!prefixed) { free(joined); return NULL; }
    prefixed[0] = '.';
    prefixed[1] = '/';
    memcpy(prefixed + 2, joined, n + 1);
    free(joined);
    return prefixed;
}

char *cf_module_name_from_path(const char *path) {
    const char *raw = path ? path : "main";
    size_t rawlen = strlen(raw);
    if (rawlen >= 5 && strcmp(raw + rawlen - 5, ".wren") == 0) rawlen -= 5;
    int already_relative = rawlen >= 2 && raw[0] == '.' &&
                           (raw[1] == '/' ||
                            (raw[1] == '.' && rawlen >= 3 && raw[2] == '/'));
    int absolute = rawlen > 0 && raw[0] == '/';
    size_t prefix = (!absolute && !already_relative) ? 2u : 0u;
    char *name = (char *)malloc(prefix + rawlen + 1);
    if (!name) return NULL;
    if (prefix) { name[0] = '.'; name[1] = '/'; }
    memcpy(name + prefix, raw, rawlen);
    name[prefix + rawlen] = '\0';
    return name;
}

char *cf_module_file_path(const char *module_name) {
    size_t n = strlen(module_name);
    int has_ext = n >= 5 && strcmp(module_name + n - 5, ".wren") == 0;
    char *path = (char *)malloc(n + 6);
    if (!path) return NULL;
    memcpy(path, module_name, n);
    if (!has_ext) memcpy(path + n, ".wren", 6);
    else path[n] = '\0';
    return path;
}

char *cf_module_read_file(const char *module_name, size_t *out_len) {
    char *path = cf_module_file_path(module_name);
    if (!path) return NULL;
    cf_safe_check_read(path, "module", 0);
    FILE *f = cf_safe_fopen(path);
    free(path);
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long size = ftell(f);
    if (size < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    char *buf = (char *)malloc((size_t)size + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) { free(buf); return NULL; }
    buf[got] = '\0';
    if (out_len) *out_len = got;
    return buf;
}
