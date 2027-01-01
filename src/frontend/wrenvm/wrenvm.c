/*
 * Hosted Wren baseline runner.
 *
 * This profile embeds the pinned upstream Wren VM (0.4.0) for semantic
 * conformance and as the future fallback runtime for native compilation.  It
 * runs source directly; it does not emit CFabric netlist code.  MicroWren
 * (--lang=wren or the .wren extension) remains the static native/HLS profile.
 */
#include "frontend/frontend.h"
#include "policy.h"
#if CF_LEGACY_MICRO
#include "wren.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* AUDIT[GREEN] WRENVM-01 (source): forwards VM output cleanly to stdout */
static void wrenvm_write(WrenVM *vm, const char *text) {
    (void)vm;
    fputs(text, stdout);
}

/* AUDIT[GREEN] WRENVM-02 (source): matches upstream Wren error/stack-trace format */
static void wrenvm_error(WrenVM *vm, WrenErrorType type, const char *module,
                         int line, const char *message) {
    (void)vm;
    switch (type) {
        case WREN_ERROR_COMPILE:
            fprintf(stderr, "[%s line %d] %s\n", module, line, message);
            break;
        case WREN_ERROR_RUNTIME:
            fprintf(stderr, "%s\n", message);
            break;
        case WREN_ERROR_STACK_TRACE:
            fprintf(stderr, "[%s line %d] in %s\n", module, line, message);
            break;
    }
}

static char *wrenvm_strdup(const char *s) {
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n + 1);
    return p;
}

/* AUDIT[GREEN] WRENVM-03 (source): preserves builtin names per resolveModuleFn contract */
static bool wrenvm_is_builtin_module(const char *name) {
    return strcmp(name, "random") == 0 || strcmp(name, "meta") == 0;
}

/* Lexically normalize an absolute or relative module path.  The result has no
 * trailing slash and no "." segments; leading ".." segments are preserved for
 * relative paths. */
/* AUDIT[GREEN] WRENVM-04 (source): safe path normalization for abs/rel/dot/dotdot */
static char *wrenvm_normalize_path(const char *path) {
    size_t len = strlen(path);
    bool absolute = len > 0 && path[0] == '/';
    char *copy = wrenvm_strdup(path);
    if (!copy) return NULL;
    char **parts = (char **)malloc((len / 2 + 2) * sizeof(char *));
    if (!parts) {
        free(copy);
        return NULL;
    }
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
            if (nparts > 0 && strcmp(parts[nparts - 1], "..") != 0) {
                nparts--;
                continue;
            }
            if (absolute) continue;
        }
        parts[nparts++] = start;
    }
    size_t outlen = absolute ? 1u : 0u;
    for (int i = 0; i < nparts; i++) outlen += strlen(parts[i]) + (i ? 1u : 0u);
    if (outlen == 0) outlen = 1;
    char *out = (char *)malloc(outlen + 1);
    if (!out) {
        free(parts);
        free(copy);
        return NULL;
    }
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

static char *wrenvm_join_module(const char *importer, const char *module) {
    /* AUDIT[ORANGE] WRENVM-05 (source): dead local variable ilen (and unused errno.h) */
    size_t ilen = strlen(importer);
    size_t mlen = strlen(module);
    const char *slash = NULL;
    for (const char *p = importer; *p; p++) {
        if (*p == '/') slash = p;
    }
    size_t dlen = slash ? (size_t)(slash - importer) : 0u;
    if (dlen == 0) dlen = 1; /* "." */
    char *joined = (char *)malloc(dlen + 1 + mlen + 1);
    if (!joined) return NULL;
    if (slash) memcpy(joined, importer, dlen);
    else joined[0] = '.';
    joined[dlen] = '/';
    memcpy(joined + dlen + 1, module, mlen + 1);
    char *normalized = wrenvm_normalize_path(joined);
    free(joined);
    return normalized;
}

static char *wrenvm_relative_module_path(char *path) {
    /* AUDIT[ORANGE] WRENVM-06 (source): checks path[0]=='.' instead of './' or '../' */
    if (!path || path[0] == '/' || path[0] == '.' ) return path;
    size_t n = strlen(path);
    char *prefixed = (char *)malloc(n + 3);
    if (!prefixed) {
        free(path);
        return NULL;
    }
    prefixed[0] = '.';
    prefixed[1] = '/';
    memcpy(prefixed + 2, path, n + 1);
    free(path);
    return prefixed;
}

/* AUDIT[ORANGE] WRENVM-07 (source): does not strip .wren suffix unlike wrenvm_module_name */
static const char *wrenvm_resolve_module(WrenVM *vm, const char *importer,
                                         const char *module) {
    (void)vm;
    if (wrenvm_is_builtin_module(module)) return module; /* keep logical built-in name */
    if (module[0] == '/') return wrenvm_normalize_path(module);
    bool relative = module[0] == '.' &&
                    (module[1] == '/' || (module[1] == '.' && module[2] == '/'));
    if (!relative) {
        /* CLI-style convenience: bare imports resolve beside the importer. */
        if (!importer || !strchr(importer, '/')) return module;
    }
    /* Keep the leading "./" spelling used by upstream's module tests and stack
     * traces so module identity and expected diagnostics stay compatible. */
    return wrenvm_relative_module_path(wrenvm_join_module(importer, module));
}

static void wrenvm_module_complete(WrenVM *vm, const char *name,
                                   WrenLoadModuleResult result) {
    (void)vm;
    (void)name;
    free((void *)result.source);
}

/* AUDIT[GREEN] WRENVM-08 (source): safe-checks read and frees on partial read */
static char *wrenvm_read_file(const char *path, size_t *out_len) {
    cf_safe_check_read(path, "module", 0);
    FILE *f = cf_safe_fopen(path);
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)size + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        free(buf);
        return NULL;
    }
    buf[got] = '\0';
    if (out_len) *out_len = got;
    return buf;
}

/* AUDIT[GREEN] WRENVM-09 (source): appends .wren and returns zeroed result on error */
static WrenLoadModuleResult wrenvm_load_module(WrenVM *vm, const char *module) {
    (void)vm;
    WrenLoadModuleResult result;
    memset(&result, 0, sizeof(result));
    size_t n = strlen(module);
    bool has_ext = n >= 5 && strcmp(module + n - 5, ".wren") == 0;
    char *path = (char *)malloc(n + 6);
    if (!path) return result;
    memcpy(path, module, n);
    if (!has_ext) memcpy(path + n, ".wren", 6);
    else path[n] = '\0';
    char *source = wrenvm_read_file(path, NULL);
    free(path);
    if (!source) return result;
    result.source = source;
    result.onComplete = wrenvm_module_complete;
    return result;
}

/* AUDIT[ORANGE] WRENVM-10 (source): strips .wren but skips wrenvm_normalize_path */
static char *wrenvm_module_name(const char *path) {
    const char *raw = path ? path : "main";
    size_t rawlen = strlen(raw);
    if (rawlen >= 5 && strcmp(raw + rawlen - 5, ".wren") == 0) rawlen -= 5;
    bool already_relative = rawlen >= 2 && raw[0] == '.' &&
                            (raw[1] == '/' || (raw[1] == '.' && rawlen >= 3 && raw[2] == '/'));
    bool absolute = rawlen > 0 && raw[0] == '/';
    size_t prefix = (!absolute && !already_relative) ? 2u : 0u;
    char *name = (char *)malloc(prefix + rawlen + 1);
    if (!name) return NULL;
    if (prefix) {
        name[0] = '.';
        name[1] = '/';
    }
    memcpy(name + prefix, raw, rawlen);
    name[prefix + rawlen] = '\0';
    return name;
}

int cf_wrenvm_run(const char *path, const char *source) {
    WrenConfiguration config;
    wrenInitConfiguration(&config);
    config.writeFn = wrenvm_write;
    config.errorFn = wrenvm_error;
    config.resolveModuleFn = wrenvm_resolve_module;
    config.loadModuleFn = wrenvm_load_module;

    const char *stress = cf_safe_getenv("CF_WREN_GC_STRESS");
    bool gc_stress = stress && stress[0] && strcmp(stress, "0") != 0;

    WrenVM *vm = wrenNewVM(&config);
    if (!vm) {
        fprintf(stderr, "cfabric: wrenvm: could not create Wren VM\n");
        return 1;
    }
    /* AUDIT[ORANGE] WRENVM-11 (source): mutates process-global GC stress flag via inline extern */
    extern void cfWrenSetGcStress(int enabled);
    if (gc_stress) cfWrenSetGcStress(1);
    char *module = wrenvm_module_name(path);
    if (!module) {
        fprintf(stderr, "cfabric: wrenvm: out of memory\n");
        wrenFreeVM(vm);
        return 1;
    }
    WrenInterpretResult result = wrenInterpret(vm, module, source);
    free(module);
    if (gc_stress) cfWrenSetGcStress(0);
    wrenFreeVM(vm);
    fflush(stdout);
    /* Match upstream's test runner: EX_DATAERR / EX_SOFTWARE. */
    if (result == WREN_RESULT_COMPILE_ERROR) return 65;
    if (result == WREN_RESULT_RUNTIME_ERROR) return 70;
    return 0;
}
#endif /* CF_LEGACY_MICRO */
