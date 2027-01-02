#include "manifest.h"
#include "provider.h"
#include "toml.h"
#include "util.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    CfPkgManifestError *error;
    int failed;
} Ctx;

static void fail(Ctx *ctx, int line, int column, const char *fmt, ...) {
    if (ctx->failed) return;
    ctx->failed = 1;
    if (!ctx->error) return;
    ctx->error->line = line > 0 ? line : 1;
    ctx->error->column = column > 0 ? column : 1;
    va_list args;
    va_start(args, fmt);
    vsnprintf(ctx->error->message, sizeof(ctx->error->message), fmt, args);
    va_end(args);
}

static char *dup_string(const char *text, size_t length) {
    char *copy = (char *)malloc(length + 1);
    if (!copy) return NULL;
    if (length) memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

static void free_dependency_fields(CfPkgDependency *dep) {
    free(dep->name);
    free(dep->path);
    free(dep->package);
    free(dep->version);
    free(dep->git);
    free(dep->git_branch);
    free(dep->git_tag);
    free(dep->git_rev);
    free(dep->registry);
    for (size_t i = 0; i < dep->feature_count; i++)
        free(dep->features[i]);
    free(dep->features);
    memset(dep, 0, sizeof(*dep));
}

static CfPkgTomlEntry *find_entry(const CfPkgTomlValue *table,
                                  const char *key) {
    if (!table || table->kind != CFPKG_TOML_TABLE) return NULL;
    size_t length = strlen(key);
    for (size_t i = 0; i < table->as.table.count; i++) {
        CfPkgTomlEntry *entry = &table->as.table.entries[i];
        if (entry->key_len == length && !memcmp(entry->key, key, length))
            return entry;
    }
    return NULL;
}

static int is_identifier_start(int c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static int is_identifier_char(int c) {
    return is_identifier_start(c) || (c >= '0' && c <= '9') || c == '-';
}

int cfpkg_valid_package_name(const char *name) {
    if (!name || !name[0]) return 0;
    size_t length = strlen(name);
    if (length > 64) return 0;
    if (!is_identifier_start((unsigned char)name[0])) return 0;
    for (size_t i = 1; i < length; i++) {
        if (!is_identifier_char((unsigned char)name[i])) return 0;
    }
    return 1;
}

static int parse_numeric_component(const char **cursor) {
    const char *p = *cursor;
    if (*p < '0' || *p > '9') return 0;
    if (*p == '0' && p[1] >= '0' && p[1] <= '9') return 0;
    while (*p >= '0' && *p <= '9') p++;
    *cursor = p;
    return 1;
}

static int valid_suffix_chars(const char *text, size_t length) {
    if (!length) return 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)text[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
              (c >= 'a' && c <= 'z') || c == '.' || c == '-'))
            return 0;
    }
    return 1;
}

int cfpkg_valid_semver(const char *version) {
    if (!version) return 0;
    const char *p = version;
    if (!parse_numeric_component(&p) || *p != '.') return 0;
    p++;
    if (!parse_numeric_component(&p) || *p != '.') return 0;
    p++;
    if (!parse_numeric_component(&p)) return 0;
    if (*p == '-') {
        p++;
        const char *start = p;
        while (*p && *p != '+') {
            unsigned char c = (unsigned char)*p;
            if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                  (c >= 'a' && c <= 'z') || c == '.' || c == '-'))
                return 0;
            p++;
        }
        if (!valid_suffix_chars(start, (size_t)(p - start))) return 0;
    }
    if (*p == '+') {
        p++;
        const char *start = p;
        while (*p) {
            unsigned char c = (unsigned char)*p;
            if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                  (c >= 'a' && c <= 'z') || c == '.' || c == '-'))
                return 0;
            p++;
        }
        if (!valid_suffix_chars(start, (size_t)(p - start))) return 0;
    }
    return *p == '\0';
}

static int valid_profile_name(const char *name) {
    if (!name || !name[0]) return 0;
    size_t length = strlen(name);
    if (length > 64) return 0;
    for (size_t i = 0; i < length; i++) {
        if (!is_identifier_char((unsigned char)name[i])) return 0;
    }
    return 1;
}

static int valid_bin_name(const char *name) {
    return cfpkg_valid_package_name(name);
}

static int valid_relative_path(const char *path) {
    if (!path || !path[0]) return 0;
    if (path[0] == '/') return 0;
    if (strlen(path) > 1024) return 0;
    const char *start = path;
    for (const char *p = path;; p++) {
        if (*p != '/' && *p != '\0') continue;
        size_t length = (size_t)(p - start);
        if (length == 0) return 0;
        if (length == 2 && start[0] == '.' && start[1] == '.') return 0;
        if (*p == '\0') break;
        start = p + 1;
    }
    return 1;
}

static char *take_string(Ctx *ctx, const CfPkgTomlValue *value,
                         const char *label) {
    if (!value || value->kind != CFPKG_TOML_STRING) {
        int line = value ? value->line : 1;
        int column = value ? value->column : 1;
        fail(ctx, line, column, "expected a string for '%s'", label);
        return NULL;
    }
    if (memchr(value->as.string.data, '\0', value->as.string.length)) {
        fail(ctx, value->line, value->column,
             "'%s' must not contain NUL bytes", label);
        return NULL;
    }
    if (value->as.string.length > 65535) {
        fail(ctx, value->line, value->column, "'%s' is too long", label);
        return NULL;
    }
    char *copy = dup_string(value->as.string.data, value->as.string.length);
    if (!copy) {
        fail(ctx, 1, 1, "out of memory");
        return NULL;
    }
    return copy;
}

static char *require_string(Ctx *ctx, const CfPkgTomlValue *table,
                            const char *key, const char *label,
                            int missing_line, int missing_column) {
    CfPkgTomlEntry *entry = find_entry(table, key);
    if (!entry) {
        fail(ctx, missing_line, missing_column, "missing required key '%s'",
             label);
        return NULL;
    }
    return take_string(ctx, entry->value, label);
}

static int extract_string_array(Ctx *ctx, const CfPkgTomlValue *value,
                                const char *label, char ***out,
                                size_t *out_count);

static int validate_package(Ctx *ctx, const CfPkgTomlValue *root,
                            CfPkgManifest *manifest) {
    CfPkgTomlEntry *package_entry = find_entry(root, "package");
    if (!package_entry) {
        fail(ctx, 1, 1, "missing required [package] table");
        return 0;
    }
    if (package_entry->value->kind != CFPKG_TOML_TABLE) {
        fail(ctx, package_entry->line, package_entry->column,
             "[package] must be a table");
        return 0;
    }
    const CfPkgTomlValue *package = package_entry->value;
    static const char *allowed[] = {"name", "version", "language", "kind",
                                    "build", "toolchain", "pkg-config", "frameworks", "inputs", NULL};
    for (size_t i = 0; i < package->as.table.count; i++) {
        CfPkgTomlEntry *entry = &package->as.table.entries[i];
        int ok = 0;
        for (size_t j = 0; allowed[j]; j++) {
            if (entry->key_len == strlen(allowed[j]) &&
                !memcmp(entry->key, allowed[j], entry->key_len)) {
                ok = 1;
                break;
            }
        }
        if (!ok) {
            fail(ctx, entry->line, entry->column,
                 "unknown key 'package.%.*s'", (int)entry->key_len, entry->key);
            return 0;
        }
    }
    CfPkgTomlEntry *inputs = find_entry(package, "inputs");
    if (inputs) {
        if (!extract_string_array(ctx, inputs->value, "package.inputs",
                                  &manifest->inputs, &manifest->input_count)) return 0;
        if (!manifest->input_count) {
            fail(ctx, inputs->line, inputs->column, "package.inputs cannot be empty");
            return 0;
        }
        for (size_t i = 0; i < manifest->input_count; i++) {
            const char *path = manifest->inputs[i];
            const char *wild = strpbrk(path, "*?");
            if (!valid_relative_path(path) || strpbrk(path, ":\\") ||
                (wild && strchr(wild, '/')) || strstr(path, "**")) {
                fail(ctx, inputs->line, inputs->column,
                     "package.inputs requires relative paths with wildcards only in filenames");
                return 0;
            }
        }
    }
    int pkg_line = package_entry->line;
    int pkg_column = package_entry->column;
    manifest->name = require_string(ctx, package, "name", "package.name",
                                    pkg_line, pkg_column);
    if (!manifest->name) return 0;
    if (!cfpkg_valid_package_name(manifest->name)) {
        CfPkgTomlEntry *entry = find_entry(package, "name");
        fail(ctx, entry ? entry->value->line : pkg_line,
             entry ? entry->value->column : pkg_column,
             "invalid package name '%s' (expected 1-64 characters: letters, digits, '_' or '-', not starting with '-')",
             manifest->name);
        return 0;
    }
    manifest->version = require_string(ctx, package, "version",
                                       "package.version", pkg_line, pkg_column);
    if (!manifest->version) return 0;
    if (!cfpkg_valid_semver(manifest->version)) {
        CfPkgTomlEntry *entry = find_entry(package, "version");
        fail(ctx, entry ? entry->value->line : pkg_line,
             entry ? entry->value->column : pkg_column,
             "invalid package version '%s' (expected MAJOR.MINOR.PATCH)",
             manifest->version);
        return 0;
    }
    manifest->language = require_string(ctx, package, "language",
                                        "package.language", pkg_line,
                                        pkg_column);
    if (!manifest->language) return 0;
    const char *language = cfpkg_language_name(manifest->language);
    if (!language) {
        CfPkgTomlEntry *entry = find_entry(package, "language");
        fail(ctx, entry ? entry->value->line : pkg_line,
             entry ? entry->value->column : pkg_column,
             "unsupported language '%s'", manifest->language);
        return 0;
    }
    if (strcmp(language, manifest->language)) {
        free(manifest->language);
        manifest->language = dup_string(language, strlen(language));
        if (!manifest->language) { fail(ctx, 1, 1, "out of memory"); return 0; }
    }
    CfPkgTomlEntry *tool = find_entry(package, "toolchain");
    if (tool) {
        char *name = take_string(ctx, tool->value, "package.toolchain");
        if (!name) return 0;
        manifest->use_cargo = !strcmp(name, "cargo");
        manifest->use_cc = !strcmp(name, "cc");
        manifest->use_make = !strcmp(name, "make");
        manifest->use_configure = !strcmp(name, "configure");
        manifest->use_meson = !strcmp(name, "meson");
        manifest->use_cmake = !strcmp(name, "cmake");
        int external = manifest->use_cc || manifest->use_make || manifest->use_configure ||
                       manifest->use_meson || manifest->use_cmake;
        int valid = !strcmp(name, "cfabric") ||
                    (manifest->use_cargo && !strcmp(manifest->language, "rust")) ||
                    (external && !strcmp(manifest->language, "c"));
        free(name);
        if (!valid) {
            fail(ctx, tool->line, tool->column,
                 "package.toolchain must be 'cfabric', 'cc'/'make'/'configure'/'meson'/'cmake' for C, or, for Rust, 'cargo'");
            return 0;
        }
    }
    if (manifest->use_cc) {
        const CfPkgTomlValue *build = cfpkg_toml_table_get(root, "build");
        const CfPkgTomlValue *includes = cfpkg_toml_table_get(build, "includes");
        if (includes && !extract_string_array(ctx, includes, "build.includes",
                                               &manifest->build_includes, &manifest->build_include_count))
            return 0;
    }
    CfPkgTomlEntry *pc = find_entry(package, "pkg-config");
    if (pc) {
        if (!extract_string_array(ctx, pc->value, "package.pkg-config",
                                  &manifest->pkg_config, &manifest->pkg_config_count))
            return 0;
        if (manifest->use_cargo || manifest->use_make || manifest->use_configure ||
            manifest->use_meson || manifest->use_cmake || !strcmp(manifest->language, "wrenvm")) {
            fail(ctx, pc->line, pc->column, "package.pkg-config requires a native cfabric build");
            return 0;
        }
        for (size_t i = 0; i < manifest->pkg_config_count; i++) {
            const char *name = manifest->pkg_config[i];
            if (!*name || *name == '-' || strpbrk(name, "\r\n") ||
                strspn(name, " \t,") == strlen(name)) {
                fail(ctx, pc->line, pc->column, "invalid package.pkg-config entry '%s'", name);
                return 0;
            }
        }
    }
    CfPkgTomlEntry *fw = find_entry(package, "frameworks");
    if (fw) {
        if (manifest->use_cc || manifest->use_make || manifest->use_configure ||
            manifest->use_meson || manifest->use_cmake || manifest->use_cargo) {
            fail(ctx, fw->line, fw->column, "package.frameworks requires the cfabric toolchain");
            return 0;
        }
        if (!extract_string_array(ctx, fw->value, "package.frameworks",
                                  &manifest->frameworks, &manifest->framework_count))
            return 0;
        for (size_t i = 0; i < manifest->framework_count; i++) {
            if (!cfpkg_valid_package_name(manifest->frameworks[i])) {
                fail(ctx, fw->line, fw->column, "invalid framework name '%s'", manifest->frameworks[i]);
                return 0;
            }
        }
    }
    CfPkgTomlEntry *kind_entry = find_entry(package, "kind");
    if (kind_entry) {
        manifest->kind = take_string(ctx, kind_entry->value, "package.kind");
        if (!manifest->kind) return 0;
        if (strcmp(manifest->kind, "bin") != 0 &&
            strcmp(manifest->kind, "lib") != 0) {
            fail(ctx, kind_entry->value->line, kind_entry->value->column,
                 "invalid package kind '%s' (expected 'bin' or 'lib')",
                 manifest->kind);
            return 0;
        }
    } else {
        manifest->kind = dup_string("bin", 3);
        if (!manifest->kind) {
            fail(ctx, 1, 1, "out of memory");
            return 0;
        }
    }
    CfPkgTomlEntry *build_entry = find_entry(package, "build");
    if (build_entry) {
        const CfPkgTomlValue *value = build_entry->value;
        if (value->kind == CFPKG_TOML_BOOL) {
            manifest->build_disabled = !value->as.boolean;
        } else if (value->kind == CFPKG_TOML_STRING) {
            char *path = take_string(ctx, value, "package.build");
            if (!path) return 0;
            if (!valid_relative_path(path)) {
                fail(ctx, value->line, value->column,
                     "invalid build script path '%s' (must be a relative path inside the package)",
                     path);
                free(path);
                return 0;
            }
            manifest->build_script_path = path;
        } else {
            fail(ctx, value->line, value->column,
                 "package.build must be a relative path string or false");
            return 0;
        }
    }
    return 1;
}

static char *dup_literal(const char *text) {
    return dup_string(text, strlen(text));
}

static const char *lang_source_ext(const char *language) {
    return cfpkg_language_ext(language);
}

static char *bin_name_from_path(const char *path, const char *package_name,
                                const char *language) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *ext = lang_source_ext(language);
    char main_name[32];
    snprintf(main_name, sizeof(main_name), "main%s", ext);
    if (!strcmp(base, main_name)) return dup_literal(package_name);
    size_t len = strlen(base);
    size_t elen = strlen(ext);
    if (len > elen && !strcmp(base + len - elen, ext)) len -= elen;
    return dup_string(base, len);
}

/* Metadata exposes the entry point of a native target. Its remaining
 * source files and compiler options belong to the native build planner. */
static int native_target_key(const char *key) {
    static const char *keys[] = {"sources", "groups", "exclude", "type", "links",
        "flags", "includes", "defines", "ldflags", "libs", "pkg-config", "depends", NULL};
    for (size_t i = 0; keys[i]; i++)
        if (!strcmp(keys[i], key)) return 1;
    return 0;
}

static int append_bin(Ctx *ctx, CfPkgManifest *manifest,
                      const CfPkgTomlValue *table, int line, int column) {
    char *name = NULL;
    char *path = NULL;
    if (table) {
        static const char *allowed[] = {"name", "path", NULL};
        for (size_t i = 0; i < table->as.table.count; i++) {
            CfPkgTomlEntry *entry = &table->as.table.entries[i];
            int ok = manifest->use_cc && native_target_key(entry->key);
            if (!strcmp(entry->key, "extra-sources") &&
                (!strcmp(manifest->language, "swift") ||
                 (!strcmp(manifest->language, "c") && !manifest->use_cc && !manifest->use_make &&
                  !manifest->use_configure && !manifest->use_meson && !manifest->use_cmake)))
                ok = 1;
            for (size_t j = 0; allowed[j]; j++) {
                if (entry->key_len == strlen(allowed[j]) &&
                    !memcmp(entry->key, allowed[j], entry->key_len)) {
                    ok = 1;
                    break;
                }
            }
            if (!ok) {
                fail(ctx, entry->line, entry->column, "unknown key 'bin.%.*s'",
                     (int)entry->key_len, entry->key);
                return 0;
            }
        }
        CfPkgTomlEntry *name_entry = find_entry(table, "name");
        if (name_entry) {
            name = take_string(ctx, name_entry->value, "bin.name");
            if (!name) return 0;
        }
        CfPkgTomlEntry *path_entry = find_entry(table, "path");
        if (path_entry) {
            path = take_string(ctx, path_entry->value, "bin.path");
            if (!path) {
                free(name);
                return 0;
            }
        }
    }
    if (!name && path) {
        name = bin_name_from_path(path, manifest->name, manifest->language);
        if (!name) {
            free(path);
            fail(ctx, 1, 1, "out of memory");
            return 0;
        }
    }
    if (!name) {
        name = dup_literal(manifest->name);
        if (!name) {
            free(path);
            fail(ctx, 1, 1, "out of memory");
            return 0;
        }
    }
    if (!path) {
        size_t plen = strlen(name) + 32;
        path = (char *)malloc(plen);
        if (!path) {
            free(name);
            fail(ctx, 1, 1, "out of memory");
            return 0;
        }
        const char *ext = lang_source_ext(manifest->language);
        if (!strcmp(name, manifest->name))
            snprintf(path, plen, "src/main%s", ext);
        else
            snprintf(path, plen, "src/bin/%s%s", name, ext);
    }
    if (!valid_bin_name(name)) {
        fail(ctx, line, column, "invalid binary name '%s'", name);
        free(name);
        free(path);
        return 0;
    }
    if (!valid_relative_path(path)) {
        fail(ctx, line, column,
             "invalid binary path '%s' (must be a relative path inside the package)",
             path);
        free(name);
        free(path);
        return 0;
    }
    for (size_t i = 0; i < manifest->bin_count; i++) {
        if (!strcmp(manifest->bins[i].name, name)) {
            fail(ctx, line, column, "duplicate binary name '%s'", name);
            free(name);
            free(path);
            return 0;
        }
        if (!strcmp(manifest->bins[i].path, path)) {
            fail(ctx, line, column, "duplicate binary path '%s'", path);
            free(name);
            free(path);
            return 0;
        }
    }
    CfPkgBinary *grown = (CfPkgBinary *)realloc(
        manifest->bins, (manifest->bin_count + 1) * sizeof(*grown));
    if (!grown) {
        fail(ctx, 1, 1, "out of memory");
        free(name);
        free(path);
        return 0;
    }
    manifest->bins = grown;
    CfPkgBinary *bin = &manifest->bins[manifest->bin_count++];
    *bin = (CfPkgBinary){.name = name, .path = path};
    CfPkgTomlEntry *extra = table ? find_entry(table, "extra-sources") : NULL;
    if (extra) {
        if (!extract_string_array(ctx, extra->value, "bin.extra-sources",
                                  &bin->extra_sources, &bin->extra_source_count)) return 0;
        int is_c = !strcmp(manifest->language, "c");
        const char *label = is_c ? "extra" : "Swift";
        if (bin->extra_source_count >= 256) {
            fail(ctx, extra->line, extra->column, "at most 256 %s sources per binary", label);
            return 0;
        }
        for (size_t i = 0; i < bin->extra_source_count; i++) {
            const char *src = bin->extra_sources[i];
            const char *ext = strrchr(src, '.');
            /* The selected compiler owns the frontend registry. Keep binary
             * link inputs out of the source list even on ELF targets. */
            if (!valid_relative_path(src) || *src == '-' || !ext || !ext[1] || strchr(ext, '/') ||
                (!is_c && strcmp(ext, ".swift")) || !strcmp(ext, ".o") || !strcmp(ext, ".a") ||
                !strcmp(ext, ".so") || !strcmp(ext, ".dylib")) {
                fail(ctx, extra->line, extra->column, "invalid %s source '%s'", label, src);
                return 0;
            }
            for (size_t j = 0; j <= i; j++) {
                if (!strcmp(src, j == i ? path : bin->extra_sources[j])) {
                    fail(ctx, extra->line, extra->column, "duplicate %s source '%s'", label, src);
                    return 0;
                }
            }
        }
    }
    if (manifest->bin_count == 1) {
        manifest->bin_name = dup_literal(name);
        manifest->bin_path = dup_literal(path);
        if (!manifest->bin_name || !manifest->bin_path) {
            fail(ctx, 1, 1, "out of memory");
            return 0;
        }
    }
    return 1;
}

static int validate_bins(Ctx *ctx, const CfPkgTomlValue *root,
                         CfPkgManifest *manifest) {
    CfPkgTomlEntry *bin_entry = find_entry(root, "bin");
    if (!bin_entry) {
        if (strcmp(manifest->kind, "bin") == 0) {
            if (!append_bin(ctx, manifest, NULL, 1, 1)) return 0;
        }
        return 1;
    }
    const CfPkgTomlValue *bin = bin_entry->value;
    if (bin->kind == CFPKG_TOML_TABLE) {
        int line = 1, column = 1;
        CfPkgTomlEntry *name_entry = find_entry(bin, "name");
        CfPkgTomlEntry *path_entry = find_entry(bin, "path");
        if (name_entry) { line = name_entry->value->line; column = name_entry->value->column; }
        else if (path_entry) { line = path_entry->value->line; column = path_entry->value->column; }
        if (!append_bin(ctx, manifest, bin, line, column)) return 0;
        /* Point errors at the unknown key rather than the bin header where possible. */
        return 1;
    }
    if (bin->kind == CFPKG_TOML_ARRAY &&
        (bin->flags & CFPKG_TOML_FLAG_AOT)) {
        if (!bin->as.array.count) {
            fail(ctx, bin->line, bin->column,
                 "[[bin]] must contain at least one entry");
            return 0;
        }
        for (size_t i = 0; i < bin->as.array.count; i++) {
            const CfPkgTomlValue *item = bin->as.array.items[i];
            if (item->kind != CFPKG_TOML_TABLE) {
                fail(ctx, item->line, item->column,
                     "each [[bin]] entry must be a table");
                return 0;
            }
            int line = item->line;
            int column = item->column;
            CfPkgTomlEntry *name_entry = find_entry(item, "name");
            CfPkgTomlEntry *path_entry = find_entry(item, "path");
            if (name_entry) { line = name_entry->value->line; column = name_entry->value->column; }
            else if (path_entry) { line = path_entry->value->line; column = path_entry->value->column; }
            if (!append_bin(ctx, manifest, item, line, column)) return 0;
        }
        return 1;
    }
    fail(ctx, bin_entry->line, bin_entry->column,
         "bin must be a table ([bin]) or an array of tables ([[bin]])");
    return 0;
}

static int validate_lib(Ctx *ctx, const CfPkgTomlValue *root,
                        CfPkgManifest *manifest) {
    CfPkgTomlEntry *lib_entry = find_entry(root, "lib");
    if (strcmp(manifest->kind, "lib") != 0 && !lib_entry) return 1;
    manifest->has_lib = 1;
    manifest->lib_name = dup_string(manifest->name, strlen(manifest->name));
    {
        char lib_rel[32];
        snprintf(lib_rel, sizeof(lib_rel), "src/lib%s",
                 lang_source_ext(manifest->language));
        manifest->lib_path = dup_string(lib_rel, strlen(lib_rel));
    }
    if (!manifest->lib_name || !manifest->lib_path) {
        fail(ctx, 1, 1, "out of memory");
        return 0;
    }
    if (!lib_entry) return 1;
    if (lib_entry->value->kind != CFPKG_TOML_TABLE) {
        fail(ctx, lib_entry->line, lib_entry->column, "[lib] must be a table");
        return 0;
    }
    const CfPkgTomlValue *lib = lib_entry->value;
    static const char *allowed[] = {"name", "path", NULL};
    for (size_t i = 0; i < lib->as.table.count; i++) {
        CfPkgTomlEntry *entry = &lib->as.table.entries[i];
        int ok = manifest->use_cc && (native_target_key(entry->key) ||
            !strcmp(entry->key, "version") || !strcmp(entry->key, "soversion"));
        for (size_t j = 0; allowed[j]; j++) {
            if (entry->key_len == strlen(allowed[j]) &&
                !memcmp(entry->key, allowed[j], entry->key_len)) {
                ok = 1;
                break;
            }
        }
        if (!ok) {
            fail(ctx, entry->line, entry->column, "unknown key 'lib.%.*s'",
                 (int)entry->key_len, entry->key);
            return 0;
        }
    }
    CfPkgTomlEntry *name_entry = find_entry(lib, "name");
    if (name_entry) {
        char *name = take_string(ctx, name_entry->value, "lib.name");
        if (!name) return 0;
        if (!cfpkg_valid_package_name(name)) {
            fail(ctx, name_entry->value->line, name_entry->value->column,
                 "invalid library name '%s'", name);
            free(name);
            return 0;
        }
        free(manifest->lib_name);
        manifest->lib_name = name;
    }
    CfPkgTomlEntry *path_entry = find_entry(lib, "path");
    if (path_entry) {
        char *path = take_string(ctx, path_entry->value, "lib.path");
        if (!path) return 0;
        if (!valid_relative_path(path)) {
            fail(ctx, path_entry->value->line, path_entry->value->column,
                 "invalid library path '%s' (must be a relative path inside the package)",
                 path);
            free(path);
            return 0;
        }
        free(manifest->lib_path);
        manifest->lib_path = path;
    }
    return 1;
}

static int valid_list_name(const char *name, size_t len);
static const CfPkgDependency *find_dependency(const CfPkgManifest *manifest,
                                               const char *name, size_t length) {
    for (size_t i = 0; i < manifest->dependency_count; i++) {
        const CfPkgDependency *dep = &manifest->dependencies[i];
        if (strlen(dep->name) == length &&
            !memcmp(dep->name, name, length))
            return dep;
    }
    return NULL;
}

static int validate_dependencies(Ctx *ctx, const CfPkgTomlValue *root,
                                 const char *table_key,
                                 CfPkgDependency **out_deps,
                                 size_t *out_count) {
    CfPkgTomlEntry *deps_entry = find_entry(root, table_key);
    *out_deps = NULL;
    *out_count = 0;
    if (!deps_entry) return 1;
    if (deps_entry->value->kind != CFPKG_TOML_TABLE) {
        fail(ctx, deps_entry->line, deps_entry->column,
             "%s must be a table", table_key);
        return 0;
    }
    const CfPkgTomlValue *deps = deps_entry->value;
    if (!deps->as.table.count) return 1;
    CfPkgDependency *list = (CfPkgDependency *)calloc(deps->as.table.count,
                                                       sizeof(*list));
    if (!list) {
        fail(ctx, 1, 1, "out of memory");
        return 0;
    }
    size_t count = 0;
    CfPkgDependency parsed;
    memset(&parsed, 0, sizeof(parsed));
    for (size_t i = 0; i < deps->as.table.count; i++) {
        CfPkgTomlEntry *entry = &deps->as.table.entries[i];
        char *dep_name = dup_string(entry->key, entry->key_len);
        if (!dep_name) {
            fail(ctx, 1, 1, "out of memory");
            goto fail_cleanup;
        }
        if (!cfpkg_valid_package_name(dep_name)) {
            fail(ctx, entry->line, entry->column,
                 "invalid dependency name '%.*s'", (int)entry->key_len,
                 entry->key);
            free(dep_name);
            goto fail_cleanup;
        }
        if (entry->value->kind != CFPKG_TOML_TABLE) {
            fail(ctx, entry->line, entry->column,
                 "dependency '%s' must be a table with path, version or git", dep_name);
            free(dep_name);
            goto fail_cleanup;
        }
        const CfPkgTomlValue *dep = entry->value;
        static const char *allowed[] = {"path", "version", "git", "branch",
                                        "tag", "rev", "registry", "package",
                                        "optional", "default-features",
                                        "features", NULL};
        for (size_t j = 0; j < dep->as.table.count; j++) {
            CfPkgTomlEntry *field = &dep->as.table.entries[j];
            int ok = 0;
            for (size_t k = 0; allowed[k]; k++) {
                if (field->key_len == strlen(allowed[k]) &&
                    !memcmp(field->key, allowed[k], field->key_len)) {
                    ok = 1;
                    break;
                }
            }
            if (!ok) {
                fail(ctx, field->line, field->column,
                     "unknown key '%s.%s.%.*s'", table_key, dep_name,
                     (int)field->key_len, field->key);
                free(dep_name);
                goto fail_cleanup;
            }
        }
        memset(&parsed, 0, sizeof(parsed));
        parsed.name = dep_name;
        CfPkgTomlEntry *path_entry = find_entry(dep, "path");
        CfPkgTomlEntry *version_entry = find_entry(dep, "version");
        CfPkgTomlEntry *git_entry = find_entry(dep, "git");
        CfPkgTomlEntry *branch_entry = find_entry(dep, "branch");
        CfPkgTomlEntry *tag_entry = find_entry(dep, "tag");
        CfPkgTomlEntry *rev_entry = find_entry(dep, "rev");
        CfPkgTomlEntry *registry_entry = find_entry(dep, "registry");
        if (git_entry) {
            parsed.source = CFPKG_DEP_GIT;
            parsed.git = take_string(ctx, git_entry->value, "dependency git");
            if (!parsed.git) goto fail_parsed;
            if (!parsed.git[0]) {
                fail(ctx, git_entry->value->line, git_entry->value->column,
                     "dependency '%s' has an empty git source", dep_name);
                goto fail_parsed;
            }
            if (branch_entry) {
                parsed.git_branch = take_string(ctx, branch_entry->value,
                                                "dependency branch");
                if (!parsed.git_branch) goto fail_parsed;
            }
            if (tag_entry) {
                parsed.git_tag = take_string(ctx, tag_entry->value,
                                             "dependency tag");
                if (!parsed.git_tag) goto fail_parsed;
            }
            if (rev_entry) {
                parsed.git_rev = take_string(ctx, rev_entry->value,
                                             "dependency rev");
                if (!parsed.git_rev) goto fail_parsed;
            }
            if (parsed.git_branch && parsed.git_tag)
                fail(ctx, git_entry->value->line, git_entry->value->column,
                     "dependency '%s': branch and tag are mutually exclusive",
                     dep_name);
            if (parsed.git_branch && parsed.git_rev)
                fail(ctx, git_entry->value->line, git_entry->value->column,
                     "dependency '%s': branch and rev are mutually exclusive",
                     dep_name);
            if (parsed.git_tag && parsed.git_rev)
                fail(ctx, git_entry->value->line, git_entry->value->column,
                     "dependency '%s': tag and rev are mutually exclusive",
                     dep_name);
            if (ctx->failed) goto fail_parsed;
            if (path_entry) {
                fail(ctx, path_entry->line, path_entry->column,
                     "dependency '%s': path and git are mutually exclusive",
                     dep_name);
                goto fail_parsed;
            }
            if (registry_entry) {
                fail(ctx, registry_entry->line, registry_entry->column,
                     "dependency '%s': registry and git are mutually exclusive",
                     dep_name);
                goto fail_parsed;
            }
            if (version_entry) {
                parsed.version = take_string(ctx, version_entry->value,
                                             "dependency version");
                if (!parsed.version) goto fail_parsed;
            }
        } else if (path_entry) {
            parsed.source = CFPKG_DEP_PATH;
            parsed.path = take_string(ctx, path_entry->value,
                                      "dependency path");
            if (!parsed.path) goto fail_parsed;
            if (!parsed.path[0]) {
                fail(ctx, path_entry->value->line, path_entry->value->column,
                     "dependency '%s' has an empty path", dep_name);
                goto fail_parsed;
            }
            if (version_entry) {
                parsed.version = take_string(ctx, version_entry->value,
                                             "dependency version");
                if (!parsed.version) goto fail_parsed;
            }
            if (branch_entry || tag_entry || rev_entry)
                fail(ctx, entry->line, entry->column,
                     "dependency '%s': branch/tag/rev require git", dep_name);
            if (registry_entry)
                fail(ctx, registry_entry->line, registry_entry->column,
                     "dependency '%s': registry requires version", dep_name);
            if (ctx->failed) goto fail_parsed;
        } else if (version_entry) {
            parsed.source = CFPKG_DEP_REGISTRY;
            parsed.version = take_string(ctx, version_entry->value,
                                         "dependency version");
            if (!parsed.version) goto fail_parsed;
            if (!parsed.version[0]) {
                fail(ctx, version_entry->value->line,
                     version_entry->value->column,
                     "dependency '%s' has an empty version requirement",
                     dep_name);
                goto fail_parsed;
            }
            if (branch_entry || tag_entry || rev_entry)
                fail(ctx, entry->line, entry->column,
                     "dependency '%s': branch/tag/rev require git", dep_name);
            if (registry_entry) {
                parsed.registry = take_string(ctx, registry_entry->value,
                                              "dependency registry");
                if (!parsed.registry) goto fail_parsed;
                if (!parsed.registry[0]) {
                    fail(ctx, registry_entry->value->line,
                         registry_entry->value->column,
                         "dependency '%s' has an empty registry name", dep_name);
                    goto fail_parsed;
                }
            }
            if (ctx->failed) goto fail_parsed;
        } else {
            fail(ctx, entry->line, entry->column,
                 "dependency '%s' is missing a source (path, version or git)",
                 dep_name);
            goto fail_parsed;
        }
        CfPkgTomlEntry *package_entry = find_entry(dep, "package");
        if (package_entry) {
            parsed.package = take_string(ctx, package_entry->value,
                                         "dependency package");
            if (!parsed.package) goto fail_parsed;
            if (!cfpkg_valid_package_name(parsed.package)) {
                fail(ctx, package_entry->value->line,
                     package_entry->value->column,
                     "invalid dependency package name '%s'", parsed.package);
                goto fail_parsed;
            }
        }
        CfPkgTomlEntry *optional_entry = find_entry(dep, "optional");
        if (optional_entry) {
            if (optional_entry->value->kind != CFPKG_TOML_BOOL) {
                fail(ctx, optional_entry->value->line,
                     optional_entry->value->column,
                     "dependency '%s': optional must be a boolean", dep_name);
                goto fail_parsed;
            }
            parsed.optional = optional_entry->value->as.boolean;
        }
        parsed.default_features = 1;
        CfPkgTomlEntry *df_entry = find_entry(dep, "default-features");
        if (df_entry) {
            if (df_entry->value->kind != CFPKG_TOML_BOOL) {
                fail(ctx, df_entry->value->line, df_entry->value->column,
                     "dependency '%s': default-features must be a boolean",
                     dep_name);
                goto fail_parsed;
            }
            parsed.default_features = df_entry->value->as.boolean;
        }
        CfPkgTomlEntry *features_entry = find_entry(dep, "features");
        if (features_entry) {
            char label[160];
            snprintf(label, sizeof(label), "dependencies.%s.features", dep_name);
            if (!extract_string_array(ctx, features_entry->value, label,
                                      &parsed.features, &parsed.feature_count))
                goto fail_parsed;
            for (size_t j = 0; j < parsed.feature_count; j++) {
                if (!valid_list_name(parsed.features[j],
                                     strlen(parsed.features[j]))) {
                    fail(ctx, features_entry->value->line,
                         features_entry->value->column,
                         "dependency '%s' has invalid feature name '%s'",
                         dep_name, parsed.features[j]);
                    goto fail_parsed;
                }
            }
        }
        list[count++] = parsed;
        memset(&parsed, 0, sizeof(parsed));
    }
    *out_deps = list;
    *out_count = count;
    return 1;

fail_parsed:
    free_dependency_fields(&parsed);
fail_cleanup:
    for (size_t i = 0; i < count; i++)
        free_dependency_fields(&list[i]);
    free(list);
    return 0;
}

static int validate_profile_table(Ctx *ctx, const char *profile_name,
                                  const CfPkgTomlValue *table,
                                  CfPkgProfile *profile) {
    profile->name = dup_string(profile_name, strlen(profile_name));
    if (!profile->name) {
        fail(ctx, 1, 1, "out of memory");
        return 0;
    }
    for (size_t i = 0; i < table->as.table.count; i++) {
        CfPkgTomlEntry *entry = &table->as.table.entries[i];
        if (entry->key_len == 5 && !memcmp(entry->key, "debug", 5)) {
            if (entry->value->kind != CFPKG_TOML_BOOL) {
                fail(ctx, entry->value->line, entry->value->column,
                     "profile.%s.debug must be a boolean", profile_name);
                return 0;
            }
            profile->debug_set = 1;
            profile->debug = entry->value->as.boolean;
        } else if (entry->key_len == 5 && !memcmp(entry->key, "flags", 5)) {
            if (entry->value->kind != CFPKG_TOML_ARRAY) {
                fail(ctx, entry->value->line, entry->value->column,
                     "profile.%s.flags must be an array of strings",
                     profile_name);
                return 0;
            }
            size_t count = entry->value->as.array.count;
            if (count) {
                profile->flags = (char **)calloc(count, sizeof(*profile->flags));
                if (!profile->flags) {
                    fail(ctx, 1, 1, "out of memory");
                    return 0;
                }
            }
            for (size_t j = 0; j < count; j++) {
                const CfPkgTomlValue *item = entry->value->as.array.items[j];
                if (item->kind != CFPKG_TOML_STRING) {
                    fail(ctx, item->line, item->column,
                         "profile.%s.flags must contain only strings",
                         profile_name);
                    return 0;
                }
                if (memchr(item->as.string.data, '\0',
                           item->as.string.length)) {
                    fail(ctx, item->line, item->column,
                         "profile.%s.flags entries must not contain NUL bytes",
                         profile_name);
                    return 0;
                }
                char *flag = dup_string(item->as.string.data,
                                        item->as.string.length);
                if (!flag) {
                    fail(ctx, 1, 1, "out of memory");
                    return 0;
                }
                profile->flags[j] = flag;
                profile->flag_count++;
            }
        } else {
            fail(ctx, entry->line, entry->column,
                 "unknown key 'profile.%s.%.*s'", profile_name,
                 (int)entry->key_len, entry->key);
            return 0;
        }
    }
    return 1;
}

static void free_profile(CfPkgProfile *profile) {
    free(profile->name);
    for (size_t i = 0; i < profile->flag_count; i++) free(profile->flags[i]);
    free(profile->flags);
    memset(profile, 0, sizeof(*profile));
}


static int valid_list_name(const char *name, size_t len) {
    if (!len || len > 64) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static int extract_string_array(Ctx *ctx, const CfPkgTomlValue *value,
                                const char *label, char ***out,
                                size_t *out_count) {
    if (value->kind != CFPKG_TOML_ARRAY) {
        fail(ctx, value->line, value->column, "%s must be an array of strings",
             label);
        return 0;
    }
    size_t count = value->as.array.count;
    char **items = count ? (char **)calloc(count, sizeof(*items)) : NULL;
    if (count && !items) {
        fail(ctx, 1, 1, "out of memory");
        return 0;
    }
    for (size_t i = 0; i < count; i++) {
        const CfPkgTomlValue *item = value->as.array.items[i];
        if (item->kind != CFPKG_TOML_STRING) {
            fail(ctx, item->line, item->column,
                 "%s must contain only strings", label);
            for (size_t j = 0; j < i; j++) free(items[j]);
            free(items);
            return 0;
        }
        if (memchr(item->as.string.data, '\0', item->as.string.length)) {
            fail(ctx, item->line, item->column,
                 "%s entries must not contain NUL bytes", label);
            for (size_t j = 0; j < i; j++) free(items[j]);
            free(items);
            return 0;
        }
        char *copy = dup_string(item->as.string.data, item->as.string.length);
        if (!copy) {
            fail(ctx, 1, 1, "out of memory");
            for (size_t j = 0; j < i; j++) free(items[j]);
            free(items);
            return 0;
        }
        items[i] = copy;
    }
    *out = items;
    *out_count = count;
    return 1;
}

static int validate_features(Ctx *ctx, const CfPkgTomlValue *root,
                             CfPkgManifest *manifest) {
    CfPkgTomlEntry *entry = find_entry(root, "features");
    if (!entry) return 1;
    if (entry->value->kind != CFPKG_TOML_TABLE) {
        fail(ctx, entry->line, entry->column, "features must be a table");
        return 0;
    }
    const CfPkgTomlValue *features = entry->value;
    size_t count = features->as.table.count;
    if (!count) return 1;
    manifest->features = (CfPkgFeature *)calloc(count, sizeof(*manifest->features));
    if (!manifest->features) {
        fail(ctx, 1, 1, "out of memory");
        return 0;
    }
    manifest->feature_count = count;
    for (size_t i = 0; i < count; i++) {
        CfPkgTomlEntry *fe = &features->as.table.entries[i];
        if (!valid_list_name(fe->key, fe->key_len)) {
            fail(ctx, fe->line, fe->column, "invalid feature name '%.*s'",
                 (int)fe->key_len, fe->key);
            return 0;
        }
        manifest->features[i].name = dup_string(fe->key, fe->key_len);
        if (!manifest->features[i].name) {
            fail(ctx, 1, 1, "out of memory");
            return 0;
        }
    }
    for (size_t i = 0; i < count; i++) {
        CfPkgTomlEntry *fe = &features->as.table.entries[i];
        char label[128];
        snprintf(label, sizeof(label), "features.%.*s", (int)fe->key_len,
                 fe->key);
        CfPkgFeature *feature = &manifest->features[i];
        const CfPkgTomlValue *members = fe->value;
        if (fe->value->kind == CFPKG_TOML_TABLE) {
            members = NULL;
            for (size_t k = 0; k < fe->value->as.table.count; k++) {
                CfPkgTomlEntry *field = &fe->value->as.table.entries[k];
                const char *key = field->key;
                if (!strcmp(key, "enables")) {
                    members = field->value;
                } else if (!strcmp(key, "description") || !strcmp(key, "category")) {
                    char *text = take_string(ctx, field->value, key);
                    if (!text) return 0;
                    if (!strcmp(key, "description")) feature->description = text;
                    else feature->category = text;
                } else if (!strcmp(key, "requires") || !strcmp(key, "conflicts")) {
                    int hard = !strcmp(key, "requires");
                    char ***names = hard ? &feature->requires : &feature->conflicts;
                    size_t *n = hard ? &feature->require_count : &feature->conflict_count;
                    if (!extract_string_array(ctx, field->value, key, names, n)) return 0;
                    for (size_t j = 0; j < *n; j++) {
                        if (cfpkg_manifest_find_feature(manifest, (*names)[j])) continue;
                        fail(ctx, field->line, field->column, "unknown feature '%s' in %s.%s",
                             (*names)[j], label, key);
                        return 0;
                    }
                } else if (!manifest->use_cc) {
                    fail(ctx, field->line, field->column, "unknown key '%s.%s'", label, key);
                    return 0;
                }
            }
        }
        if (!members) continue;
        if (!extract_string_array(ctx, members, label, &feature->members, &feature->member_count))
            return 0;
        for (size_t j = 0; j < feature->member_count; j++) {
            const char *member = feature->members[j];
            size_t mlen = strlen(member);
            const CfPkgTomlValue *item = members->as.array.items[j];
            if (mlen >= 4 && !memcmp(member, "dep:", 4)) {
                const char *dep_name = member + 4;
                const CfPkgDependency *dep =
                    find_dependency(manifest, dep_name, strlen(dep_name));
                if (!dep) {
                    fail(ctx, item->line, item->column,
                         "feature '%s' references unknown dependency '%s'",
                         manifest->features[i].name, dep_name);
                    return 0;
                }
                if (!dep->optional) {
                    fail(ctx, item->line, item->column,
                         "feature '%s' references non-optional dependency '%s'",
                         manifest->features[i].name, dep_name);
                    return 0;
                }
                continue;
            }
            const char *slash = strchr(member, '/');
            if (slash) {
                int weak = slash > member && slash[-1] == '?';
                size_t dep_len = (size_t)(slash - member) -
                                 (weak ? (size_t)1 : (size_t)0);
                const char *feature_name = slash + 1;
                if (!dep_len) {
                    fail(ctx, item->line, item->column,
                         "feature '%s' has invalid dependency feature '%s'",
                         manifest->features[i].name, member);
                    return 0;
                }
                const CfPkgDependency *dep =
                    find_dependency(manifest, member, dep_len);
                if (!dep) {
                    fail(ctx, item->line, item->column,
                         "feature '%s' references unknown dependency '%.*s'",
                         manifest->features[i].name, (int)dep_len, member);
                    return 0;
                }
                if (!valid_list_name(feature_name, strlen(feature_name))) {
                    fail(ctx, item->line, item->column,
                         "feature '%s' has invalid dependency feature '%s/%s'",
                         manifest->features[i].name, dep->name, feature_name);
                    return 0;
                }
                continue;
            }
            if (!valid_list_name(member, mlen)) {
                fail(ctx, item->line, item->column,
                     "feature '%s' has invalid member '%s'",
                     manifest->features[i].name, member);
                return 0;
            }
            int found = !strcmp(member, "default");
            for (size_t k = 0; k < count && !found; k++) {
                if (!strcmp(manifest->features[k].name, member)) found = 1;
            }
            if (!found) {
                const CfPkgDependency *optional_dep =
                    find_dependency(manifest, member, mlen);
                if (optional_dep && optional_dep->optional) found = 1;
            }
            if (!found) {
                fail(ctx, item->line, item->column,
                     "unknown feature '%s' referenced by feature '%s'",
                     member, manifest->features[i].name);
                return 0;
            }
        }
    }
    return 1;
}

static int validate_targets(Ctx *ctx, const CfPkgTomlValue *root,
                            CfPkgManifest *manifest) {
    CfPkgTomlEntry *entry = find_entry(root, "target");
    if (!entry) return 1;
    if (entry->value->kind != CFPKG_TOML_TABLE) {
        fail(ctx, entry->line, entry->column, "target must be a table");
        return 0;
    }
    const CfPkgTomlValue *targets = entry->value;
    size_t count = targets->as.table.count;
    if (!count) return 1;
    manifest->targets = (CfPkgTarget *)calloc(count, sizeof(*manifest->targets));
    if (!manifest->targets) {
        fail(ctx, 1, 1, "out of memory");
        return 0;
    }
    manifest->target_count = count;
    for (size_t i = 0; i < count; i++) {
        CfPkgTomlEntry *te = &targets->as.table.entries[i];
        if (!valid_list_name(te->key, te->key_len)) {
            fail(ctx, te->line, te->column, "invalid target name '%.*s'",
                 (int)te->key_len, te->key);
            return 0;
        }
        char name[65];
        if (te->key_len >= sizeof(name)) {
            fail(ctx, te->line, te->column, "target name is too long");
            return 0;
        }
        memcpy(name, te->key, te->key_len);
        name[te->key_len] = '\0';
        CfPkgTarget *target = &manifest->targets[i];
        target->name = dup_string(name, te->key_len);
        if (!target->name) {
            fail(ctx, 1, 1, "out of memory");
            return 0;
        }
        if (te->value->kind != CFPKG_TOML_TABLE) {
            fail(ctx, te->line, te->column, "target.%s must be a table", name);
            return 0;
        }
        for (size_t j = 0; j < te->value->as.table.count; j++) {
            CfPkgTomlEntry *field = &te->value->as.table.entries[j];
            if (field->key_len == 7 && !memcmp(field->key, "backend", 7)) {
                if (field->value->kind != CFPKG_TOML_STRING) {
                    fail(ctx, field->value->line, field->value->column,
                         "target.%s.backend must be a string", name);
                    return 0;
                }
                if (memchr(field->value->as.string.data, '\0',
                           field->value->as.string.length)) {
                    fail(ctx, field->value->line, field->value->column,
                         "target.%s.backend must not contain NUL bytes", name);
                    return 0;
                }
                char *backend = dup_string(field->value->as.string.data,
                                           field->value->as.string.length);
                if (!backend) {
                    fail(ctx, 1, 1, "out of memory");
                    return 0;
                }
                if (strcmp(backend, "native") != 0 &&
                    strcmp(backend, "wasm") != 0 &&
                    strcmp(backend, "verilog") != 0) {
                    fail(ctx, field->value->line, field->value->column,
                         "invalid target.%s.backend '%s' (expected native, wasm or verilog)",
                         name, backend);
                    free(backend);
                    return 0;
                }
                free(target->backend);
                target->backend = backend;
            } else if (field->key_len == 5 && !memcmp(field->key, "flags", 5)) {
                char label[128];
                snprintf(label, sizeof(label), "target.%s.flags", name);
                if (target->flags) {
                    fail(ctx, field->line, field->column,
                         "duplicate target.%s.flags", name);
                    return 0;
                }
                if (!extract_string_array(ctx, field->value, label,
                                          &target->flags,
                                          &target->flag_count))
                    return 0;
            } else if (field->key_len == 6 && !memcmp(field->key, "runner", 6)) {
                char label[128];
                snprintf(label, sizeof(label), "target.%s.runner", name);
                if (target->runner) {
                    fail(ctx, field->line, field->column,
                         "duplicate target.%s.runner", name);
                    return 0;
                }
                if (!extract_string_array(ctx, field->value, label,
                                          &target->runner,
                                          &target->runner_count))
                    return 0;
            } else {
                fail(ctx, field->line, field->column,
                     "unknown key 'target.%s.%.*s'", name,
                     (int)field->key_len, field->key);
                return 0;
            }
        }
        if (!target->backend) {
            if (!strcmp(name, "host")) {
                target->backend = dup_string("native", 6);
                if (!target->backend) {
                    fail(ctx, 1, 1, "out of memory");
                    return 0;
                }
            } else {
                fail(ctx, te->line, te->column,
                     "target.%s is missing required key 'backend'", name);
                return 0;
            }
        }
    }
    return 1;
}


static int validate_workspace_pattern(Ctx *ctx, const CfPkgTomlValue *item,
                                      const char *pattern) {
    if (!pattern[0]) {
        fail(ctx, item->line, item->column, "workspace path must not be empty");
        return 0;
    }
    if (pattern[0] == '/') {
        fail(ctx, item->line, item->column,
             "workspace path '%s' must be relative", pattern);
        return 0;
    }
    const char *start = pattern;
    for (const char *p = pattern;; p++) {
        if (*p != '/' && *p != '\0') continue;
        size_t len = (size_t)(p - start);
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            fail(ctx, item->line, item->column,
                 "workspace path '%s' must stay inside the workspace", pattern);
            return 0;
        }
        if (*p == '\0') break;
        start = p + 1;
    }
    return 1;
}

static int validate_workspace(Ctx *ctx, const CfPkgTomlValue *root,
                              CfPkgManifest *manifest) {
    CfPkgTomlEntry *entry = find_entry(root, "workspace");
    if (!entry) return 1;
    if (entry->value->kind != CFPKG_TOML_TABLE) {
        fail(ctx, entry->line, entry->column, "workspace must be a table");
        return 0;
    }
    const CfPkgTomlValue *ws = entry->value;
    for (size_t i = 0; i < ws->as.table.count; i++) {
        CfPkgTomlEntry *field = &ws->as.table.entries[i];
        if (!(field->key_len == 7 && !memcmp(field->key, "members", 7)) &&
            !(field->key_len == 7 && !memcmp(field->key, "exclude", 7)) &&
            !(field->key_len == 15 &&
              !memcmp(field->key, "default-members", 15))) {
            fail(ctx, field->line, field->column,
                 "unknown key 'workspace.%.*s'", (int)field->key_len,
                 field->key);
            return 0;
        }
    }
    CfPkgTomlEntry *members = find_entry(ws, "members");
    if (!members) {
        fail(ctx, entry->line, entry->column,
             "workspace is missing required key 'workspace.members'");
        return 0;
    }
    if (!extract_string_array(ctx, members->value, "workspace.members",
                              &manifest->workspace.members,
                              &manifest->workspace.member_count))
        return 0;
    if (!manifest->workspace.member_count) {
        fail(ctx, members->value->line, members->value->column,
             "workspace.members must not be empty");
        return 0;
    }
    for (size_t i = 0; i < manifest->workspace.member_count; i++) {
        const CfPkgTomlValue *item = members->value->as.array.items[i];
        if (!validate_workspace_pattern(ctx, item,
                                        manifest->workspace.members[i]))
            return 0;
    }
    CfPkgTomlEntry *exclude = find_entry(ws, "exclude");
    if (exclude) {
        if (!extract_string_array(ctx, exclude->value, "workspace.exclude",
                                  &manifest->workspace.exclude,
                                  &manifest->workspace.exclude_count))
            return 0;
        for (size_t i = 0; i < manifest->workspace.exclude_count; i++) {
            const CfPkgTomlValue *item = exclude->value->as.array.items[i];
            if (!validate_workspace_pattern(ctx, item,
                                            manifest->workspace.exclude[i]))
                return 0;
        }
    }
    CfPkgTomlEntry *default_members = find_entry(ws, "default-members");
    if (default_members) {
        if (!extract_string_array(ctx, default_members->value,
                                  "workspace.default-members",
                                  &manifest->workspace.default_members,
                                  &manifest->workspace.default_member_count))
            return 0;
        if (!manifest->workspace.default_member_count) {
            fail(ctx, default_members->value->line,
                 default_members->value->column,
                 "workspace.default-members must not be empty");
            return 0;
        }
        for (size_t i = 0; i < manifest->workspace.default_member_count; i++) {
            const CfPkgTomlValue *item =
                default_members->value->as.array.items[i];
            if (!validate_workspace_pattern(
                    ctx, item, manifest->workspace.default_members[i]))
                return 0;
        }
    }
    return 1;
}

static int validate_profiles(Ctx *ctx, const CfPkgTomlValue *root,
                             CfPkgManifest *manifest) {
    CfPkgTomlEntry *profile_entry = find_entry(root, "profile");
    if (!profile_entry) return 1;
    if (profile_entry->value->kind != CFPKG_TOML_TABLE) {
        fail(ctx, profile_entry->line, profile_entry->column,
             "profile must be a table");
        return 0;
    }
    const CfPkgTomlValue *profiles = profile_entry->value;
    for (size_t i = 0; i < profiles->as.table.count; i++) {
        CfPkgTomlEntry *entry = &profiles->as.table.entries[i];
        if (entry->key_len >= 64) {
            fail(ctx, entry->line, entry->column, "invalid profile name");
            return 0;
        }
        char name[65];
        memcpy(name, entry->key, entry->key_len);
        name[entry->key_len] = '\0';
        if (!valid_profile_name(name)) {
            fail(ctx, entry->line, entry->column, "invalid profile name '%s'",
                 name);
            return 0;
        }
        if (entry->value->kind != CFPKG_TOML_TABLE) {
            fail(ctx, entry->line, entry->column,
                 "profile.%s must be a table", name);
            return 0;
        }
        CfPkgProfile *grown = (CfPkgProfile *)realloc(
            manifest->profiles,
            (manifest->profile_count + 1) * sizeof(*manifest->profiles));
        if (!grown) {
            fail(ctx, 1, 1, "out of memory");
            return 0;
        }
        manifest->profiles = grown;
        CfPkgProfile *profile = &manifest->profiles[manifest->profile_count++];
        memset(profile, 0, sizeof(*profile));
        if (!validate_profile_table(ctx, name, entry->value, profile)) {
            free_profile(profile);
            manifest->profile_count--;
            return 0;
        }
    }
    return 1;
}

int cfpkg_manifest_parse(const char *source, size_t length,
                         CfPkgManifest **out, CfPkgManifestError *error) {
    if (error) memset(error, 0, sizeof(*error));
    if (!source || !out) return -1;
    CfPkgTomlValue *root = NULL;
    CfPkgTomlError toml_error;
    if (cfpkg_toml_parse(source, length, &root, &toml_error) != 0) {
        if (error) {
            error->line = toml_error.line;
            error->column = toml_error.column;
            snprintf(error->message, sizeof(error->message), "%s",
                     toml_error.message);
        }
        return -1;
    }
    Ctx ctx = {.error = error, .failed = 0};
    CfPkgManifest *manifest = (CfPkgManifest *)calloc(1, sizeof(*manifest));
    if (!manifest) {
        fail(&ctx, 1, 1, "out of memory");
        cfpkg_toml_free(root);
        return -1;
    }
    const char *toolchain = cfpkg_toml_table_get_string(
        cfpkg_toml_table_get(root, "package"), "toolchain", NULL);
    int native = toolchain && !strcmp(toolchain, "cc");
    static const char *native_keys[] = {"include", "build", "group", "file", "task",
        "rule", "platform", "arch", "toolchain", "vars", "probe", "install", NULL};
    static const char *allowed_root[] = {"package", "bin", "lib",
                                         "dependencies", "dev-dependencies", "build-dependencies",
                                         "features", "profile", "target", "fmt",
                                         "workspace", NULL};
    for (size_t i = 0; i < root->as.table.count && !ctx.failed; i++) {
        CfPkgTomlEntry *entry = &root->as.table.entries[i];
        int ok = 0;
        for (size_t j = 0; native && native_keys[j]; j++)
            if (!strcmp(entry->key, native_keys[j])) ok = 1;
        for (size_t j = 0; allowed_root[j]; j++) {
            if (entry->key_len == strlen(allowed_root[j]) &&
                !memcmp(entry->key, allowed_root[j], entry->key_len)) {
                ok = 1;
                break;
            }
        }
        if (!ok) {
            fail(&ctx, entry->line, entry->column,
                 "unknown top-level key '%.*s'", (int)entry->key_len,
                 entry->key);
        }
    }
    manifest->has_package = find_entry(root, "package") != NULL;
    manifest->has_workspace = find_entry(root, "workspace") != NULL;
    if (!ctx.failed && !manifest->has_package && !manifest->has_workspace) {
        fail(&ctx, 1, 1, "missing required [package] table (or [workspace])");
    }
    if (!ctx.failed && manifest->has_workspace)
        validate_workspace(&ctx, root, manifest);
    if (!ctx.failed && manifest->has_package)
        validate_package(&ctx, root, manifest);
    if (!ctx.failed && manifest->has_package) {
        if (!ctx.failed) validate_lib(&ctx, root, manifest);
        if (!ctx.failed) validate_bins(&ctx, root, manifest);
        if (!ctx.failed)
            validate_dependencies(&ctx, root, "dependencies",
                                  &manifest->dependencies,
                                  &manifest->dependency_count);
        if (!ctx.failed)
            validate_dependencies(&ctx, root, "dev-dependencies",
                                  &manifest->dev_dependencies,
                                  &manifest->dev_dependency_count);
        if (!ctx.failed)
            validate_dependencies(&ctx, root, "build-dependencies",
                                  &manifest->build_dependencies,
                                  &manifest->build_dependency_count);
        if (!ctx.failed)
            validate_features(&ctx, root, manifest);
        if (!ctx.failed)
            validate_targets(&ctx, root, manifest);
        if (!ctx.failed)
            validate_profiles(&ctx, root, manifest);
    } else if (!ctx.failed && manifest->has_workspace && !manifest->has_package) {
        for (size_t i = 0; i < root->as.table.count; i++) {
            CfPkgTomlEntry *entry = &root->as.table.entries[i];
            if (!(entry->key_len == 9 && !memcmp(entry->key, "workspace", 9))) {
                fail(&ctx, entry->line, entry->column,
                     "virtual workspace manifests only support [workspace] (found '%.*s')",
                     (int)entry->key_len, entry->key);
                break;
            }
        }
    }
    cfpkg_toml_free(root);
    if (ctx.failed) {
        cfpkg_manifest_free(manifest);
        return -1;
    }
    *out = manifest;
    return 0;
}

void cfpkg_manifest_free(CfPkgManifest *manifest) {
    if (!manifest) return;
    free(manifest->name);
    free(manifest->version);
    free(manifest->language);
    free(manifest->kind);
    for (size_t i = 0; i < manifest->input_count; i++) free(manifest->inputs[i]);
    free(manifest->inputs);
    for (size_t i = 0; i < manifest->pkg_config_count; i++)
        free(manifest->pkg_config[i]);
    free(manifest->pkg_config);
    for (size_t i = 0; i < manifest->framework_count; i++)
        free(manifest->frameworks[i]);
    free(manifest->frameworks);
    for (size_t i = 0; i < manifest->build_include_count; i++)
        free(manifest->build_includes[i]);
    free(manifest->build_includes);
    free(manifest->build_script_path);
    free(manifest->bin_name);
    free(manifest->bin_path);
    free(manifest->lib_name);
    free(manifest->lib_path);
    for (size_t i = 0; i < manifest->bin_count; i++) {
        free(manifest->bins[i].name);
        free(manifest->bins[i].path);
        for (size_t j = 0; j < manifest->bins[i].extra_source_count; j++)
            free(manifest->bins[i].extra_sources[j]);
        free(manifest->bins[i].extra_sources);
    }
    free(manifest->bins);
    for (size_t i = 0; i < manifest->dependency_count; i++)
        free_dependency_fields(&manifest->dependencies[i]);
    free(manifest->dependencies);
    for (size_t i = 0; i < manifest->dev_dependency_count; i++)
        free_dependency_fields(&manifest->dev_dependencies[i]);
    free(manifest->dev_dependencies);
    for (size_t i = 0; i < manifest->build_dependency_count; i++)
        free_dependency_fields(&manifest->build_dependencies[i]);
    free(manifest->build_dependencies);
    for (size_t i = 0; i < manifest->feature_count; i++) {
        CfPkgFeature *feature = &manifest->features[i];
        free(feature->name);
        free(feature->description);
        free(feature->category);
        for (size_t j = 0; j < feature->require_count; j++) free(feature->requires[j]);
        for (size_t j = 0; j < feature->conflict_count; j++) free(feature->conflicts[j]);
        free(feature->requires);
        free(feature->conflicts);
        for (size_t j = 0; j < manifest->features[i].member_count; j++)
            free(manifest->features[i].members[j]);
        free(manifest->features[i].members);
    }
    free(manifest->features);
    for (size_t i = 0; i < manifest->target_count; i++) {
        free(manifest->targets[i].name);
        free(manifest->targets[i].backend);
        for (size_t j = 0; j < manifest->targets[i].flag_count; j++)
            free(manifest->targets[i].flags[j]);
        free(manifest->targets[i].flags);
        for (size_t j = 0; j < manifest->targets[i].runner_count; j++)
            free(manifest->targets[i].runner[j]);
        free(manifest->targets[i].runner);
    }
    free(manifest->targets);
    for (size_t i = 0; i < manifest->workspace.member_count; i++)
        free(manifest->workspace.members[i]);
    free(manifest->workspace.members);
    for (size_t i = 0; i < manifest->workspace.exclude_count; i++)
        free(manifest->workspace.exclude[i]);
    free(manifest->workspace.exclude);
    for (size_t i = 0; i < manifest->workspace.default_member_count; i++)
        free(manifest->workspace.default_members[i]);
    free(manifest->workspace.default_members);
    for (size_t i = 0; i < manifest->profile_count; i++)
        free_profile(&manifest->profiles[i]);
    free(manifest->profiles);
    free(manifest);
}

const CfPkgProfile *cfpkg_manifest_find_profile(const CfPkgManifest *manifest,
                                                const char *name) {
    if (!manifest || !name) return NULL;
    for (size_t i = 0; i < manifest->profile_count; i++) {
        if (!strcmp(manifest->profiles[i].name, name))
            return &manifest->profiles[i];
    }
    return NULL;
}

const CfPkgFeature *cfpkg_manifest_find_feature(const CfPkgManifest *manifest,
                                                const char *name) {
    if (!manifest || !name) return NULL;
    for (size_t i = 0; i < manifest->feature_count; i++)
        if (!strcmp(manifest->features[i].name, name))
            return &manifest->features[i];
    return NULL;
}

const CfPkgTarget *cfpkg_manifest_find_target(const CfPkgManifest *manifest,
                                              const char *name) {
    if (!manifest || !name) return NULL;
    for (size_t i = 0; i < manifest->target_count; i++)
        if (!strcmp(manifest->targets[i].name, name))
            return &manifest->targets[i];
    return NULL;
}
