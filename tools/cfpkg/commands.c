#define _POSIX_C_SOURCE 200809L

#include "commands.h"

#include "manifest.h"
#include "provider.h"
#include "util.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *const new_help =
    "Usage: cfpkg new <path>\n"
    "\n"
    "Create a new binary package directory with cfabric.toml and src/main.rs.\n";

static const char *const init_help =
    "Usage: cfpkg init [path]\n"
    "\n"
    "Create cfabric.toml and src/main.rs in an existing directory (default: .).\n"
    "Existing source files are left untouched.\n";

static const char *const build_help =
    "Usage: cfpkg build [options]\n"
    "\n"
    "Build the package in the current directory or nearest parent.\n"
    "\n"
    "Options:\n"
    "  --profile <name>   Build with profile <name> (default: dev)\n"
    "  --release          Shorthand for --profile release\n"
    "  --target <name>    Build target (default: host)\n"
    "  --cfabric <path>   Path to the cfabric executable\n"
    "  -h, --help         Show this help\n";

static const char *const run_help =
    "Usage: cfpkg run [options] [-- <program args>...]\n"
    "\n"
    "Build the package and run the resulting executable.\n"
    "\n"
    "Options:\n"
    "  --profile <name>   Build with profile <name> (default: dev)\n"
    "  --release          Shorthand for --profile release\n"
    "  --target <name>    Build target (default: host)\n"
    "  --cfabric <path>   Path to the cfabric executable\n"
    "  -h, --help         Show this help\n"
    "\n"
    "Arguments after -- are passed to the program.\n";

static const char *const clean_help =
    "Usage: cfpkg clean\n"
    "\n"
    "Remove the package's target directory.\n";

static const char *const check_help =
    "Usage: cfpkg check [options]\n"
    "\n"
    "Type-check the package without emitting an executable.\n"
    "\n"
    "Options:\n"
    "  --profile <name>        Use profile <name> (default: dev)\n"
    "  --release               Shorthand for --profile release\n"
    "  --target <name>         Target name (default: host)\n"
    "  --features <list>       Enable comma- or space-separated features\n"
    "  --no-default-features   Disable the default feature set\n"
    "  --all-features          Enable every feature\n"
    "  --cfabric <path>        Path to the cfabric executable\n"
    "  -h, --help              Show this help\n";

static const char *const test_help =
    "Usage: cfpkg test [options]\n"
    "\n"
    "Build and run the package's #[test] functions on the host target.\n"
    "\n"
    "Options:\n"
    "  --profile <name>        Use profile <name> (default: dev)\n"
    "  --release               Shorthand for --profile release\n"
    "  --features <list>       Enable comma- or space-separated features\n"
    "  --no-default-features   Disable the default feature set\n"
    "  --all-features          Enable every feature\n"
    "  --cfabric <path>        Path to the cfabric executable\n"
    "  -h, --help              Show this help\n";

static const char *const manifest_template_source =
    "fn main() -> i32 {\n"
    "    println!(\"Hello, world!\");\n"
    "    0\n"
    "}\n";

static void errorf(const char *fmt, ...) {
    fputs("cfpkg: error: ", stderr);
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
}

static char *dup_text(const char *text, size_t length) {
    char *copy = (char *)malloc(length + 1);
    if (!copy) return NULL;
    if (length) memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

static char *join_path(const char *left, const char *right) {
    size_t left_len = strlen(left);
    size_t right_len = strlen(right);
    int slash = left_len > 0 && left[left_len - 1] != '/';
    char *joined = (char *)malloc(left_len + (size_t)slash + right_len + 1);
    if (!joined) return NULL;
    memcpy(joined, left, left_len);
    size_t offset = left_len;
    if (slash) joined[offset++] = '/';
    memcpy(joined + offset, right, right_len + 1);
    return joined;
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int manifest_template(char *buffer, size_t size, const char *name) {
    int written = snprintf(buffer, size,
                           "[package]\n"
                           "name = \"%s\"\n"
                           "version = \"0.1.0\"\n"
                           "language = \"rust\"\n"
                           "kind = \"bin\"\n",
                           name);
    return written > 0 && (size_t)written < size;
}

/* ------------------------------------------------------------------ */
/* new / init                                                          */
/* ------------------------------------------------------------------ */

int cfpkg_cmd_new(int argc, char **argv) {
    const char *path = NULL;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            fputs(new_help, stdout);
            return 0;
        }
        if (arg[0] == '-' && arg[1] != '\0') {
            errorf("unknown option '%s'", arg);
            return 2;
        }
        if (path) {
            errorf("unexpected argument '%s'", arg);
            return 2;
        }
        path = arg;
    }
    if (!path) {
        errorf("missing package path (usage: cfpkg new <path>)");
        return 2;
    }

    size_t path_len = strlen(path);
    while (path_len > 1 && path[path_len - 1] == '/') path_len--;
    char *dir = dup_text(path, path_len);
    if (!dir) {
        errorf("out of memory");
        return 1;
    }
    const char *name = base_name(dir);
    if (!cfpkg_valid_package_name(name)) {
        errorf("invalid package name '%s' (expected 1-64 characters: letters, digits, '_' or '-', not starting with '-')",
               name);
        free(dir);
        return 1;
    }
    if (cfpkg_path_exists(dir)) {
        errorf("path '%s' already exists", dir);
        free(dir);
        return 1;
    }

    char error[512];
    if (cfpkg_mkdir_p(dir, error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(dir);
        return 1;
    }
    char *src_dir = join_path(dir, "src");
    char *main_path = src_dir ? join_path(src_dir, "main.rs") : NULL;
    char *manifest_path = join_path(dir, "cfabric.toml");
    char manifest[256];
    int ok = src_dir && main_path && manifest_path &&
             manifest_template(manifest, sizeof(manifest), name);
    if (!ok) {
        errorf("out of memory");
        free(dir);
        free(src_dir);
        free(main_path);
        free(manifest_path);
        return 1;
    }
    if (cfpkg_mkdir_p(src_dir, error, sizeof(error)) != 0 ||
        cfpkg_write_file(manifest_path, manifest, strlen(manifest), error,
                         sizeof(error)) != 0 ||
        cfpkg_write_file(main_path, manifest_template_source,
                         strlen(manifest_template_source), error,
                         sizeof(error)) != 0) {
        errorf("%s", error);
        free(dir);
        free(src_dir);
        free(main_path);
        free(manifest_path);
        return 1;
    }
    printf("Created binary package '%s' at %s\n", name, dir);
    free(dir);
    free(src_dir);
    free(main_path);
    free(manifest_path);
    return 0;
}

static int cwd_basename(char *out, size_t out_size) {
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) return 0;
    size_t length = strlen(cwd);
    while (length > 1 && cwd[length - 1] == '/') cwd[--length] = '\0';
    const char *name = base_name(cwd);
    if (!name[0] || !strcmp(name, "/")) return 0;
    if (strlen(name) + 1 > out_size) return 0;
    strcpy(out, name);
    return 1;
}

int cfpkg_cmd_init(int argc, char **argv) {
    const char *path = NULL;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            fputs(init_help, stdout);
            return 0;
        }
        if (arg[0] == '-' && arg[1] != '\0') {
            errorf("unknown option '%s'", arg);
            return 2;
        }
        if (path) {
            errorf("unexpected argument '%s'", arg);
            return 2;
        }
        path = arg;
    }
    if (!path) path = ".";

    char error[512];
    if (!cfpkg_path_exists(path)) {
        if (cfpkg_mkdir_p(path, error, sizeof(error)) != 0) {
            errorf("%s", error);
            return 1;
        }
    } else if (!cfpkg_is_directory(path)) {
        errorf("'%s' is not a directory", path);
        return 1;
    }

    size_t path_len = strlen(path);
    while (path_len > 1 && path[path_len - 1] == '/') path_len--;
    char *dir = dup_text(path, path_len);
    if (!dir) {
        errorf("out of memory");
        return 1;
    }
    char name_buffer[256];
    const char *name = base_name(dir);
    if (!strcmp(name, ".") || !strcmp(name, "..") || !name[0]) {
        if (!cwd_basename(name_buffer, sizeof(name_buffer))) {
            errorf("cannot determine package name for '%s'", path);
            free(dir);
            return 1;
        }
        name = name_buffer;
    }
    if (!cfpkg_valid_package_name(name)) {
        errorf("invalid package name '%s' for directory '%s'", name, dir);
        free(dir);
        return 1;
    }

    char *manifest_path = join_path(dir, "cfabric.toml");
    char *src_dir = join_path(dir, "src");
    char *main_path = src_dir ? join_path(src_dir, "main.rs") : NULL;
    if (!manifest_path || !src_dir || !main_path) {
        errorf("out of memory");
        free(dir);
        free(manifest_path);
        free(src_dir);
        free(main_path);
        return 1;
    }
    if (cfpkg_path_exists(manifest_path)) {
        errorf("cfabric.toml already exists in '%s'", dir);
        free(dir);
        free(manifest_path);
        free(src_dir);
        free(main_path);
        return 1;
    }
    char manifest[256];
    if (!manifest_template(manifest, sizeof(manifest), name)) {
        errorf("package name is too long");
        free(dir);
        free(manifest_path);
        free(src_dir);
        free(main_path);
        return 1;
    }
    if (cfpkg_mkdir_p(src_dir, error, sizeof(error)) != 0 ||
        cfpkg_write_file(manifest_path, manifest, strlen(manifest), error,
                         sizeof(error)) != 0) {
        errorf("%s", error);
        free(dir);
        free(manifest_path);
        free(src_dir);
        free(main_path);
        return 1;
    }
    int status = 0;
    if (cfpkg_path_exists(main_path)) {
        if (!cfpkg_is_regular_file(main_path)) {
            errorf("'%s' exists and is not a regular file", main_path);
            status = 1;
        }
    } else if (cfpkg_write_file(main_path, manifest_template_source,
                                strlen(manifest_template_source), error,
                                sizeof(error)) != 0) {
        errorf("%s", error);
        status = 1;
    }
    if (status == 0)
        printf("Initialized binary package '%s' at %s\n", name, dir);
    free(dir);
    free(manifest_path);
    free(src_dir);
    free(main_path);
    return status;
}

/* ------------------------------------------------------------------ */
/* build / run shared                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *profile;
    int release;
    const char *target;
    const char *cfabric;
    const char *feature_args[32];
    size_t feature_arg_count;
    int no_default_features;
    int all_features;
    int help;
    int arg_start;
} BuildOptions;

static int option_error(char *error, size_t error_size, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(error, error_size, fmt, args);
    va_end(args);
    return -1;
}

static int parse_build_options(int argc, char **argv, int run_mode,
                               BuildOptions *opts, char *error,
                               size_t error_size) {
    memset(opts, 0, sizeof(*opts));
    opts->target = "host";
    opts->arg_start = argc;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (run_mode && !strcmp(arg, "--")) {
            opts->arg_start = i + 1;
            break;
        }
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            opts->help = 1;
            return 0;
        }
        if (!strcmp(arg, "--release")) {
            opts->release = 1;
            continue;
        }
        if (!strcmp(arg, "--no-default-features")) {
            opts->no_default_features = 1;
            continue;
        }
        if (!strcmp(arg, "--all-features")) {
            opts->all_features = 1;
            continue;
        }
        if (!strncmp(arg, "--features=", 11)) {
            if (!arg[11])
                return option_error(error, error_size,
                                    "--features requires a value");
            if (opts->feature_arg_count >= 32)
                return option_error(error, error_size,
                                    "too many --features arguments");
            opts->feature_args[opts->feature_arg_count++] = arg + 11;
            continue;
        }
        if (!strcmp(arg, "--features")) {
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "--features requires a value");
            if (opts->feature_arg_count >= 32)
                return option_error(error, error_size,
                                    "too many --features arguments");
            opts->feature_args[opts->feature_arg_count++] = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--profile=", 10)) {
            if (!arg[10])
                return option_error(error, error_size,
                                    "--profile requires a value");
            opts->profile = arg + 10;
            continue;
        }
        if (!strcmp(arg, "--profile")) {
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "--profile requires a value");
            opts->profile = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--target=", 9)) {
            if (!arg[9])
                return option_error(error, error_size,
                                    "--target requires a value");
            opts->target = arg + 9;
            continue;
        }
        if (!strcmp(arg, "--target")) {
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "--target requires a value");
            opts->target = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--cfabric=", 10)) {
            if (!arg[10])
                return option_error(error, error_size,
                                    "--cfabric requires a value");
            opts->cfabric = arg + 10;
            continue;
        }
        if (!strcmp(arg, "--cfabric")) {
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "--cfabric requires a value");
            opts->cfabric = argv[++i];
            continue;
        }
        if (arg[0] == '-' && arg[1] != '\0')
            return option_error(error, error_size, "unknown option '%s'", arg);
        if (run_mode)
            return option_error(error, error_size,
                                "unexpected argument '%s' (use '--' to pass arguments to the program)",
                                arg);
        return option_error(error, error_size, "unexpected argument '%s'",
                            arg);
    }
    if (opts->release && opts->profile)
        return option_error(error, error_size,
                            "--release cannot be combined with --profile");
    return 0;
}

static char *path_normalize(const char *path);

typedef struct {
    CfPkgPackageNode *nodes;
    size_t node_count;
    size_t node_cap;
    unsigned char *states;
    CfPkgManifest **owned;
    size_t owned_count;
    size_t owned_cap;
} GraphStorage;

typedef struct {
    char *root;
    CfPkgManifest *manifest;
    GraphStorage graph_storage;
    CfPkgPackageGraph graph;
} LoadedPackage;

static void graph_storage_free(GraphStorage *gs) {
    for (size_t i = 0; i < gs->node_count; i++) {
        free((char *)gs->nodes[i].crate_name);
        free((char *)gs->nodes[i].root);
        free((char *)gs->nodes[i].source_path);
        free((void *)gs->nodes[i].dep_names);
    }
    free(gs->nodes);
    free(gs->states);
    for (size_t i = 0; i < gs->owned_count; i++)
        cfpkg_manifest_free(gs->owned[i]);
    free(gs->owned);
    memset(gs, 0, sizeof(*gs));
}

static char *normalize_abs_path(const char *raw) {
    char cwd[4096];
    char *full = NULL;
    if (raw[0] == '/') {
        full = dup_text(raw, strlen(raw));
    } else {
        if (!getcwd(cwd, sizeof(cwd))) return NULL;
        char *joined = join_path(cwd, raw);
        if (!joined) return NULL;
        full = path_normalize(joined);
        free(joined);
        return full;
    }
    if (!full) return NULL;
    char *normalized = path_normalize(full);
    free(full);
    return normalized;
}

static char *path_normalize(const char *path) {
    size_t len = strlen(path);
    char *copy = dup_text(path, len);
    if (!copy) return NULL;
    char **parts = (char **)malloc((len / 2 + 3) * sizeof(char *));
    if (!parts) {
        free(copy);
        return NULL;
    }
    size_t count = 0;
    char *cursor = copy;
    while (*cursor) {
        while (*cursor == '/') cursor++;
        if (!*cursor) break;
        char *start = cursor;
        while (*cursor && *cursor != '/') cursor++;
        if (*cursor) *cursor++ = '\0';
        if (!strcmp(start, ".")) continue;
        if (!strcmp(start, "..")) {
            if (count) count--;
            continue;
        }
        parts[count++] = start;
    }
    size_t out_len = 1;
    for (size_t i = 0; i < count; i++) out_len += strlen(parts[i]) + 1;
    char *result = (char *)malloc(out_len + 1);
    if (!result) {
        free(parts);
        free(copy);
        return NULL;
    }
    char *out = result;
    *out++ = '/';
    for (size_t i = 0; i < count; i++) {
        size_t plen = strlen(parts[i]);
        memcpy(out, parts[i], plen);
        out += plen;
        if (i + 1 < count) *out++ = '/';
    }
    *out = '\0';
    free(parts);
    free(copy);
    return result;
}

static char *resolve_relative_path(const char *base, const char *path) {
    if (path[0] == '/') return normalize_abs_path(path);
    char *joined = join_path(base, path);
    if (!joined) return NULL;
    char *normalized = normalize_abs_path(joined);
    free(joined);
    return normalized;
}

static char *crate_ident_dup(const char *package_name) {
    char *ident = dup_text(package_name, strlen(package_name));
    if (!ident) return NULL;
    for (char *p = ident; *p; p++)
        if (*p == '-') *p = '_';
    return ident;
}

static int graph_add_node(LoadedPackage *pkg, const char *root_abs,
                          CfPkgManifest *manifest, int is_root,
                          int *out_index) {
    GraphStorage *gs = &pkg->graph_storage;
    for (size_t i = 0; i < gs->node_count; i++) {
        if (!strcmp(gs->nodes[i].root, root_abs)) {
            *out_index = (int)i;
            return 0;
        }
    }
    char *crate_name = crate_ident_dup(manifest->name);
    if (!crate_name) {
        errorf("out of memory");
        return 1;
    }
    for (size_t i = 0; i < gs->node_count; i++) {
        if (!strcmp(gs->nodes[i].crate_name, crate_name)) {
            errorf("two packages provide crate name '%s' (%s and %s)",
                   crate_name, gs->nodes[i].root, root_abs);
            free(crate_name);
            return 1;
        }
    }
    const char *source_rel =
        !strcmp(manifest->kind, "lib") ? manifest->lib_path : manifest->bin_path;
    char *source_abs = source_rel ? resolve_relative_path(root_abs, source_rel)
                                  : NULL;
    char *root_copy = dup_text(root_abs, strlen(root_abs));
    if (!source_abs || !root_copy) {
        errorf("out of memory");
        free(crate_name);
        free(source_abs);
        free(root_copy);
        return 1;
    }
    if (gs->node_count == gs->node_cap) {
        size_t cap = gs->node_cap ? gs->node_cap * 2 : 8;
        CfPkgPackageNode *nodes = (CfPkgPackageNode *)realloc(
            gs->nodes, cap * sizeof(*nodes));
        if (!nodes) {
            errorf("out of memory");
            free(crate_name);
            free(source_abs);
            free(root_copy);
            return 1;
        }
        gs->nodes = nodes;
        unsigned char *states = (unsigned char *)realloc(gs->states, cap);
        if (!states) {
            errorf("out of memory");
            free(crate_name);
            free(source_abs);
            free(root_copy);
            return 1;
        }
        gs->states = states;
        gs->node_cap = cap;
    }
    int index = (int)gs->node_count++;
    CfPkgPackageNode *node = &gs->nodes[index];
    memset(node, 0, sizeof(*node));
    node->crate_name = crate_name;
    node->package_name = manifest->name;
    node->version = manifest->version;
    node->language = manifest->language;
    node->root = root_copy;
    node->source_path = source_abs;
    node->manifest = manifest;
    gs->states[index] = 1; /* visiting */

    size_t dep_count = manifest->dependency_count;
    const char **dep_names = dep_count
                                 ? (const char **)calloc(dep_count,
                                                         sizeof(*dep_names))
                                 : NULL;
    if (dep_count && !dep_names) {
        errorf("out of memory");
        return 1;
    }
    for (size_t i = 0; i < dep_count; i++) {
        const CfPkgDependency *dep = &manifest->dependencies[i];
        char *dep_root = resolve_relative_path(root_abs, dep->path);
        if (!dep_root) {
            errorf("out of memory");
            free(dep_names);
            return 1;
        }
        if (!cfpkg_is_directory(dep_root)) {
            errorf("dependency '%s' path '%s' is not a directory", dep->name,
                   dep->path);
            free(dep_root);
            free(dep_names);
            return 1;
        }
        int dep_index = -1;
        for (size_t j = 0; j < gs->node_count; j++) {
            if (!strcmp(gs->nodes[j].root, dep_root)) {
                dep_index = (int)j;
                break;
            }
        }
        if (dep_index >= 0) {
            if (gs->states[dep_index] == 1) {
                errorf("dependency cycle detected involving '%s'",
                       gs->nodes[dep_index].crate_name);
                free(dep_root);
                free(dep_names);
                return 1;
            }
            char *key_ident = crate_ident_dup(dep->name);
            if (!key_ident) {
                errorf("out of memory");
                free(dep_root);
                free(dep_names);
                return 1;
            }
            if (strcmp(key_ident, gs->nodes[dep_index].crate_name) != 0) {
                errorf("dependency '%s' points to package '%s' (rename dependencies are not supported yet)",
                       dep->name, gs->nodes[dep_index].package_name);
                free(key_ident);
                free(dep_root);
                free(dep_names);
                return 1;
            }
            free(key_ident);
        } else {
            char *dep_manifest_path = join_path(dep_root, "cfabric.toml");
            if (!dep_manifest_path) {
                errorf("out of memory");
                free(dep_root);
                free(dep_names);
                return 1;
            }
            char *source = NULL;
            size_t source_len = 0;
            char error[512];
            if (cfpkg_read_file(dep_manifest_path, &source, &source_len, error,
                                sizeof(error)) != 0) {
                errorf("dependency '%s': %s", dep->name, error);
                free(dep_manifest_path);
                free(dep_root);
                free(dep_names);
                return 1;
            }
            CfPkgManifest *dep_manifest = NULL;
            CfPkgManifestError merr;
            if (cfpkg_manifest_parse(source, source_len, &dep_manifest,
                                     &merr) != 0) {
                fprintf(stderr, "%s:%d:%d: error: %s\n", dep_manifest_path,
                        merr.line, merr.column, merr.message);
                free(source);
                free(dep_manifest_path);
                free(dep_root);
                free(dep_names);
                return 1;
            }
            free(source);
            if (strcmp(dep_manifest->kind, "lib") != 0) {
                errorf("dependency '%s' must be a library package (kind = \"lib\")",
                       dep->name);
                cfpkg_manifest_free(dep_manifest);
                free(dep_manifest_path);
                free(dep_root);
                free(dep_names);
                return 1;
            }
            if (strcmp(dep_manifest->language, "rust") != 0) {
                errorf("dependency '%s' uses language '%s' (only Rust path dependencies are supported yet)",
                       dep->name, dep_manifest->language);
                cfpkg_manifest_free(dep_manifest);
                free(dep_manifest_path);
                free(dep_root);
                free(dep_names);
                return 1;
            }
            char *key_ident = crate_ident_dup(dep->name);
            char *dep_ident = crate_ident_dup(dep_manifest->name);
            if (!key_ident || !dep_ident) {
                errorf("out of memory");
                free(key_ident);
                free(dep_ident);
                cfpkg_manifest_free(dep_manifest);
                free(dep_manifest_path);
                free(dep_root);
                free(dep_names);
                return 1;
            }
            if (strcmp(key_ident, dep_ident) != 0) {
                errorf("dependency '%s' points to package '%s' (rename dependencies are not supported yet)",
                       dep->name, dep_manifest->name);
                free(key_ident);
                free(dep_ident);
                cfpkg_manifest_free(dep_manifest);
                free(dep_manifest_path);
                free(dep_root);
                free(dep_names);
                return 1;
            }
            free(key_ident);
            free(dep_ident);
            if (gs->owned_count == gs->owned_cap) {
                size_t cap = gs->owned_cap ? gs->owned_cap * 2 : 8;
                CfPkgManifest **owned = (CfPkgManifest **)realloc(
                    gs->owned, cap * sizeof(*owned));
                if (!owned) {
                    errorf("out of memory");
                    cfpkg_manifest_free(dep_manifest);
                    free(dep_manifest_path);
                    free(dep_root);
                    free(dep_names);
                    return 1;
                }
                gs->owned = owned;
                gs->owned_cap = cap;
            }
            gs->owned[gs->owned_count++] = dep_manifest;
            if (graph_add_node(pkg, dep_root, dep_manifest, 0, &dep_index) != 0) {
                free(dep_manifest_path);
                free(dep_root);
                free(dep_names);
                return 1;
            }
            free(dep_manifest_path);
        }
        dep_names[i] = gs->nodes[dep_index].crate_name;
        free(dep_root);
    }
    /* The node array may have moved while loading dependencies. */
    node = &gs->nodes[index];
    node->dep_names = dep_names;
    node->dep_count = dep_count;
    gs->states[index] = 2; /* loaded */
    if (is_root) pkg->graph.root_index = (size_t)index;
    *out_index = index;
    return 0;
}

static int build_package_graph(LoadedPackage *pkg) {
    char *root_abs = normalize_abs_path(pkg->root);
    if (!root_abs) {
        errorf("out of memory");
        return 1;
    }
    int root_index = -1;
    int status = graph_add_node(pkg, root_abs, pkg->manifest, 1, &root_index);
    free(root_abs);
    if (status != 0) return 1;
    pkg->graph.nodes = pkg->graph_storage.nodes;
    pkg->graph.node_count = pkg->graph_storage.node_count;
    pkg->graph.root_index = (size_t)root_index;
    return 0;
}

static void free_loaded(LoadedPackage *pkg) {
    graph_storage_free(&pkg->graph_storage);
    free(pkg->root);
    cfpkg_manifest_free(pkg->manifest);
    pkg->root = NULL;
    pkg->manifest = NULL;
    memset(&pkg->graph, 0, sizeof(pkg->graph));
}



static int load_package(LoadedPackage *out) {
    memset(out, 0, sizeof(*out));
    char error[512];
    out->root = cfpkg_find_package_root(error, sizeof(error));
    if (!out->root) {
        errorf("%s", error);
        return 1;
    }
    char *manifest_path = join_path(out->root, "cfabric.toml");
    if (!manifest_path) {
        errorf("out of memory");
        free_loaded(out);
        return 1;
    }
    char *source = NULL;
    size_t source_len = 0;
    if (cfpkg_read_file(manifest_path, &source, &source_len, error,
                        sizeof(error)) != 0) {
        errorf("%s", error);
        free(manifest_path);
        free_loaded(out);
        return 1;
    }
    CfPkgManifestError manifest_error;
    if (cfpkg_manifest_parse(source, source_len, &out->manifest,
                             &manifest_error) != 0) {
        fprintf(stderr, "cfabric.toml:%d:%d: error: %s\n",
                manifest_error.line, manifest_error.column,
                manifest_error.message);
        free(source);
        free(manifest_path);
        free_loaded(out);
        return 1;
    }
    free(source);
    free(manifest_path);
    if (chdir(out->root) != 0) {
        errorf("cannot enter package directory '%s': %s", out->root,
               strerror(errno));
        free_loaded(out);
        return 1;
    }
    return 0;
}

static int resolve_profile(const CfPkgManifest *manifest, const char *name,
                           CfPkgProfile *effective, char *error,
                           size_t error_size) {
    const CfPkgProfile *stored = cfpkg_manifest_find_profile(manifest, name);
    int builtin = !strcmp(name, "dev") || !strcmp(name, "release");
    if (!builtin && !stored) {
        snprintf(error, error_size,
                 "unknown profile '%s' (built-in profiles: dev, release)",
                 name);
        return -1;
    }
    memset(effective, 0, sizeof(*effective));
    effective->name = (char *)name;
    effective->debug = !strcmp(name, "dev");
    if (stored) {
        if (stored->debug_set) effective->debug = stored->debug;
        effective->flags = stored->flags;
        effective->flag_count = stored->flag_count;
    }
    return 0;
}

static const CfPkgTarget k_host_target = {"host", "native", NULL, 0, NULL, 0};

typedef struct {
    const char *names[64];
    size_t count;
} FeatureSet;

static const CfPkgTarget *resolve_target(const CfPkgManifest *manifest,
                                         const char *name, char *error,
                                         size_t error_size) {
    const CfPkgTarget *configured = cfpkg_manifest_find_target(manifest, name);
    if (configured) return configured;
    if (!strcmp(name, "host")) return &k_host_target;
    if (manifest->target_count) {
        size_t used = (size_t)snprintf(error, error_size,
                                       "unknown target '%s' (available: host",
                                       name);
        for (size_t i = 0; i < manifest->target_count &&
                           used + 4 < error_size; i++) {
            int n = snprintf(error + used, error_size - used, ", %s",
                             manifest->targets[i].name);
            if (n > 0) used += (size_t)n;
            if (used >= error_size) used = error_size - 1;
        }
        if (used + 2 < error_size) {
            snprintf(error + used, error_size - used, ")");
        }
    } else {
        snprintf(error, error_size, "unknown target '%s' (available: host)",
                 name);
    }
    return NULL;
}

static int feature_index(const CfPkgManifest *manifest, const char *name,
                         size_t len) {
    for (size_t i = 0; i < manifest->feature_count; i++) {
        if (strlen(manifest->features[i].name) == len &&
            memcmp(manifest->features[i].name, name, len) == 0)
            return (int)i;
    }
    return -1;
}

static int build_feature_set(const CfPkgManifest *manifest,
                             const BuildOptions *opts, FeatureSet *out,
                             char *error, size_t error_size) {
    memset(out, 0, sizeof(*out));
    if (manifest->feature_count > 64) {
        snprintf(error, error_size, "too many features (max 64)");
        return -1;
    }
    unsigned char enabled[64];
    memset(enabled, 0, sizeof(enabled));
    if (opts->all_features) {
        for (size_t i = 0; i < manifest->feature_count; i++) enabled[i] = 1;
    } else {
        if (!opts->no_default_features) {
            int def = feature_index(manifest, "default", 7);
            if (def >= 0) enabled[def] = 1;
        }
        for (size_t a = 0; a < opts->feature_arg_count; a++) {
            const char *text = opts->feature_args[a];
            while (*text) {
                while (*text == ',' || *text == ' ' || *text == '\t') text++;
                if (!*text) break;
                const char *start = text;
                while (*text && *text != ',' && *text != ' ' && *text != '\t')
                    text++;
                size_t len = (size_t)(text - start);
                if (len >= 64) {
                    snprintf(error, error_size, "feature name is too long");
                    return -1;
                }
                char name[64];
                memcpy(name, start, len);
                name[len] = '\0';
                int idx = feature_index(manifest, name, len);
                if (idx < 0) {
                    snprintf(error, error_size, "unknown feature '%s'", name);
                    return -1;
                }
                enabled[idx] = 1;
            }
        }
    }
    /* Transitively enable feature members. */
    int changed = 1;
    while (changed) {
        changed = 0;
        for (size_t i = 0; i < manifest->feature_count; i++) {
            if (!enabled[i]) continue;
            const CfPkgFeature *feature = &manifest->features[i];
            for (size_t j = 0; j < feature->member_count; j++) {
                const char *member = feature->members[j];
                int idx = feature_index(manifest, member, strlen(member));
                if (idx >= 0 && !enabled[idx]) {
                    enabled[idx] = 1;
                    changed = 1;
                }
            }
        }
    }
    for (size_t i = 0; i < manifest->feature_count; i++) {
        if (enabled[i]) out->names[out->count++] = manifest->features[i].name;
    }
    return 0;
}

static int do_build(const CfPkgManifest *manifest,
                    const CfPkgProfile *profile,
                    const CfPkgPackageGraph *graph,
                    const CfPkgTarget *target, const FeatureSet *features,
                    const char *cfabric_path, int check_only, int test_mode,
                    char **artifact_out) {
    const CfPkgProvider *provider = cfpkg_provider_find(manifest->language);
    if (!provider) {
        errorf("no language provider registered for '%s'", manifest->language);
        return 1;
    }
    if (!provider->validate || !provider->build) {
        errorf("language provider '%s' is not implemented yet",
               manifest->language);
        return 1;
    }
    char error[512];
    error[0] = '\0';
    if (provider->validate(manifest, test_mode, error, sizeof(error)) != 0) {
        errorf("%s", error[0] ? error : "manifest validation failed");
        return 1;
    }
    const char *source_rel =
        strcmp(manifest->kind, "lib") == 0 ? manifest->lib_path
                                           : manifest->bin_path;
    if (!source_rel || !cfpkg_is_regular_file(source_rel)) {
        errorf("source file '%s' not found", source_rel ? source_rel : "(none)");
        return 1;
    }
    const char *backend = target->backend ? target->backend : "native";
    char *artifact = NULL;
    if (!check_only) {
        const char *base_name =
            manifest->bin_name ? manifest->bin_name : manifest->name;
        const char *subdir = !strcmp(backend, "verilog") ? "rtl" : "bin";
        size_t dir_len = strlen("target//") + strlen(target->name) + 1 +
                         strlen(profile->name) + 1 + strlen(subdir) + 1;
        char *out_dir = (char *)malloc(dir_len);
        if (!out_dir) {
            errorf("out of memory");
            return 1;
        }
        snprintf(out_dir, dir_len, "target/%s/%s/%s", target->name,
                 profile->name, subdir);
        if (cfpkg_mkdir_p(out_dir, error, sizeof(error)) != 0) {
            errorf("%s", error);
            free(out_dir);
            return 1;
        }
        size_t name_len = strlen(base_name) + strlen(out_dir) + 32;
        artifact = (char *)malloc(name_len);
        if (!artifact) {
            errorf("out of memory");
            free(out_dir);
            return 1;
        }
        if (test_mode)
            snprintf(artifact, name_len, "%s/%s-test", out_dir, base_name);
        else if (!strcmp(backend, "wasm"))
            snprintf(artifact, name_len, "%s/%s.wasm", out_dir, base_name);
        else if (!strcmp(backend, "verilog"))
            snprintf(artifact, name_len, "%s/%s.v", out_dir, base_name);
        else
            snprintf(artifact, name_len, "%s/%s", out_dir, base_name);
        free(out_dir);
    }
    fprintf(stderr, "%s %s v%s (%s)\n", check_only ? "    Checking"
                                                    : "   Compiling",
            manifest->name, manifest->version, profile->name);
    CfPkgBuildRequest request;
    memset(&request, 0, sizeof(request));
    request.manifest = manifest;
    request.profile = profile;
    request.graph = graph;
    request.features = features->names;
    request.feature_count = features->count;
    request.target = target;
    request.cfabric_path = cfabric_path;
    request.output_path = artifact;
    request.check_only = check_only;
    request.test_mode = test_mode;
    int status = provider->build(&request, error, sizeof(error));
    if (status != 0) {
        if (error[0]) errorf("%s", error);
        free(artifact);
        return status;
    }
    if (artifact_out)
        *artifact_out = artifact;
    else
        free(artifact);
    return 0;
}

static int prepare_build(const BuildOptions *opts, const char *argv0,
                         LoadedPackage *pkg, CfPkgProfile *profile,
                         const CfPkgTarget **target_out, FeatureSet *features,
                         char **cfabric_path) {
    if (load_package(pkg) != 0) return 1;
    char error[512];
    if (build_package_graph(pkg) != 0) {
        free_loaded(pkg);
        return 1;
    }
    const char *profile_name =
        opts->profile ? opts->profile : (opts->release ? "release" : "dev");
    if (resolve_profile(pkg->manifest, profile_name, profile, error,
                        sizeof(error)) != 0) {
        errorf("%s", error);
        free_loaded(pkg);
        return 1;
    }
    const char *target_name = opts->target ? opts->target : "host";
    const CfPkgTarget *target =
        resolve_target(pkg->manifest, target_name, error, sizeof(error));
    if (!target) {
        errorf("%s", error);
        free_loaded(pkg);
        return 2;
    }
    if (build_feature_set(pkg->manifest, opts, features, error,
                          sizeof(error)) != 0) {
        errorf("%s", error);
        free_loaded(pkg);
        return 1;
    }
    *cfabric_path = cfpkg_find_cfabric(opts->cfabric, argv0, error,
                                       sizeof(error));
    if (!*cfabric_path) {
        errorf("%s", error);
        free_loaded(pkg);
        return 1;
    }
    *target_out = target;
    return 0;
}

/* ------------------------------------------------------------------ */
/* build / run / check / test / clean                                  */
/* ------------------------------------------------------------------ */

int cfpkg_cmd_build(int argc, char **argv, const char *argv0) {
    BuildOptions opts;
    char error[512];
    if (parse_build_options(argc, argv, 0, &opts, error, sizeof(error)) != 0) {
        errorf("%s", error);
        return 2;
    }
    if (opts.help) {
        fputs(build_help, stdout);
        return 0;
    }
    LoadedPackage pkg;
    CfPkgProfile profile;
    const CfPkgTarget *target = NULL;
    FeatureSet features;
    char *cfabric_path = NULL;
    int status = prepare_build(&opts, argv0, &pkg, &profile, &target,
                               &features, &cfabric_path);
    if (status != 0) return status;
    status = do_build(pkg.manifest, &profile, &pkg.graph, target, &features,
                      cfabric_path, 0, 0, NULL);
    free(cfabric_path);
    free_loaded(&pkg);
    return status;
}

static int write_wasm_runner(char *error, size_t error_size) {
    static const char script[] =
        "const fs = require('fs');\n"
        "const wasmPath = process.argv[2];\n"
        "let inst = null;\n"
        "let mem = null;\n"
        "function bytes() { if (!mem) mem = new Uint8Array(inst.exports.memory.buffer); return mem; }\n"
        "function cstr(ptr) {\n"
        "  const p = Number(ptr);\n"
        "  if (p <= 0) return '(null)';\n"
        "  const b = bytes(); let out = ''; let i = p;\n"
        "  while (i < b.length && b[i] !== 0) out += String.fromCharCode(b[i++]);\n"
        "  return out;\n"
        "}\n"
        "let stdout = '';\n"
        "function emit(s) { stdout += s; }\n"
        "function fmtPrintf(fmtPtr, args) {\n"
        "  const fmt = cstr(fmtPtr); let out = ''; let ai = 0;\n"
        "  for (let i = 0; i < fmt.length; i++) {\n"
        "    const ch = fmt[i];\n"
        "    if (ch !== '%') { out += ch; continue; }\n"
        "    i++; if (i >= fmt.length) break;\n"
        "    if (fmt[i] === '%') { out += '%'; continue; }\n"
        "    let left = false;\n"
        "    if (fmt[i] === '-') { left = true; i++; }\n"
        "    let width = 0;\n"
        "    while (i < fmt.length && fmt[i] >= '0' && fmt[i] <= '9') { width = width * 10 + (fmt.charCodeAt(i) - 48); i++; }\n"
        "    let prec = -1;\n"
        "    if (fmt[i] === '.') { i++; prec = 0; while (i < fmt.length && fmt[i] >= '0' && fmt[i] <= '9') { prec = prec * 10 + (fmt.charCodeAt(i) - 48); i++; } }\n"
        "    let len = 0;\n"
        "    while (i < fmt.length && 'lhz'.includes(fmt[i])) { if (fmt[i] === 'l') len++; i++; }\n"
        "    const spec = fmt[i];\n"
        "    const val = args[ai++]; let text = '';\n"
        "    if (spec === 's') { let s = cstr(val); if (prec >= 0 && s.length > prec) s = s.slice(0, prec); text = s; }\n"
        "    else if (spec === 'c') { const code = Number(BigInt.asUintN(32, BigInt(val))) & 0xff; text = String.fromCharCode(code); }\n"
        "    else if (spec === 'd' || spec === 'i') { text = BigInt.asIntN(len >= 2 ? 64 : 32, BigInt(val)).toString(); }\n"
        "    else if (spec === 'u') { text = BigInt.asUintN(len >= 2 ? 64 : 32, BigInt(val)).toString(); }\n"
        "    else if (spec === 'x' || spec === 'X') { let h = BigInt.asUintN(len >= 2 ? 64 : 32, BigInt(val)).toString(16); if (spec === 'X') h = h.toUpperCase(); text = h; }\n"
        "    else if (spec === 'p') { text = '0x' + BigInt.asUintN(32, BigInt(val)).toString(16); }\n"
        "    else if (spec === 'f' || spec === 'g' || spec === 'e') { const n = Number(val); text = spec === 'f' ? n.toFixed(prec >= 0 ? prec : 6) : String(n); }\n"
        "    else { text = String(val); }\n"
        "    while (text.length < width) text = left ? text + ' ' : ' ' + text;\n"
        "    out += text;\n"
        "  }\n"
        "  emit(out); return BigInt(out.length);\n"
        "}\n"
        "const imports = { env: {\n"
        "  printf(ptr, ...args) { return fmtPrintf(ptr, args); },\n"
        "  putchar(c) { emit(String.fromCharCode(Number(c) & 0xff)); return BigInt(c); },\n"
        "  puts(ptr) { emit(cstr(ptr) + '\\n'); return 0n; },\n"
        "  fflush() { return 0n; }\n"
        "} };\n"
        "const mod = new WebAssembly.Module(fs.readFileSync(wasmPath));\n"
        "inst = new WebAssembly.Instance(mod, imports);\n"
        "let rc = 0;\n"
        "if (inst.exports.main) rc = inst.exports.main();\n"
        "process.stdout.write(stdout);\n"
        "process.exit(Number(rc || 0) & 0xff);\n";
    if (cfpkg_mkdir_p("target/cfg", error, error_size) != 0) return -1;
    if (cfpkg_write_file("target/cfg/wasm-runner.js", script,
                         strlen(script), error, error_size) != 0)
        return -1;
    return 0;
}

int cfpkg_cmd_run(int argc, char **argv, const char *argv0) {
    BuildOptions opts;
    char error[512];
    if (parse_build_options(argc, argv, 1, &opts, error, sizeof(error)) != 0) {
        errorf("%s", error);
        return 2;
    }
    if (opts.help) {
        fputs(run_help, stdout);
        return 0;
    }
    LoadedPackage pkg;
    CfPkgProfile profile;
    const CfPkgTarget *target = NULL;
    FeatureSet features;
    char *cfabric_path = NULL;
    int status = prepare_build(&opts, argv0, &pkg, &profile, &target,
                               &features, &cfabric_path);
    if (status != 0) return status;
    char *artifact = NULL;
    status = do_build(pkg.manifest, &profile, &pkg.graph, target, &features,
                      cfabric_path, 0, 0, &artifact);
    if (status != 0) {
        free(cfabric_path);
        free_loaded(&pkg);
        return status;
    }

    int program_argc = argc - opts.arg_start;
    char **run_argv = NULL;
    const char *backend = target->backend ? target->backend : "native";
    char runner_path[512];
    runner_path[0] = '\0';
    if (target->runner_count > 0) {
        run_argv = (char **)calloc((size_t)target->runner_count +
                                       (size_t)program_argc + 2,
                                   sizeof(*run_argv));
        if (!run_argv) {
            errorf("out of memory");
            free(artifact);
            free(cfabric_path);
            free_loaded(&pkg);
            return 1;
        }
        char **expanded_args = (char **)calloc(target->runner_count,
                                               sizeof(*expanded_args));
        if (!expanded_args) {
            errorf("out of memory");
            free(run_argv);
            free(artifact);
            free(cfabric_path);
            free_loaded(&pkg);
            return 1;
        }
        size_t expanded_count = 0;
        int used = 0;
        int inserted = 0;
        for (size_t i = 0; i < target->runner_count; i++) {
            const char *arg = target->runner[i];
            const char *ph = strstr(arg, "{artifact}");
            if (!ph) {
                run_argv[used++] = (char *)arg;
                continue;
            }
            size_t prefix = (size_t)(ph - arg);
            size_t suffix = strlen(ph + 10);
            char *expanded = (char *)malloc(prefix + strlen(artifact) +
                                            suffix + 1);
            if (!expanded) {
                errorf("out of memory");
                for (size_t k = 0; k < expanded_count; k++)
                    free(expanded_args[k]);
                free(expanded_args);
                free(run_argv);
                free(artifact);
                free(cfabric_path);
                free_loaded(&pkg);
                return 1;
            }
            memcpy(expanded, arg, prefix);
            strcpy(expanded + prefix, artifact);
            strcpy(expanded + prefix + strlen(artifact), ph + 10);
            expanded_args[expanded_count++] = expanded;
            run_argv[used++] = expanded;
            inserted = 1;
        }
        if (!inserted) run_argv[used++] = artifact;
        for (int i = 0; i < program_argc; i++)
            run_argv[used++] = argv[opts.arg_start + i];
        run_argv[used] = NULL;
        status = cfpkg_run_process(run_argv);
        for (size_t k = 0; k < expanded_count; k++) free(expanded_args[k]);
        free(expanded_args);
        free(run_argv);
        free(artifact);
        free(cfabric_path);
        free_loaded(&pkg);
        return status;
    }
    if (!strcmp(backend, "wasm")) {
        if (write_wasm_runner(error, sizeof(error)) != 0) {
            errorf("%s", error);
            free(artifact);
            free(cfabric_path);
            free_loaded(&pkg);
            return 1;
        }
        snprintf(runner_path, sizeof(runner_path), "target/cfg/wasm-runner.js");
        run_argv = (char **)calloc((size_t)program_argc + 4, sizeof(*run_argv));
        if (!run_argv) {
            errorf("out of memory");
            free(artifact);
            free(cfabric_path);
            free_loaded(&pkg);
            return 1;
        }
        run_argv[0] = (char *)"node";
        run_argv[1] = runner_path;
        run_argv[2] = artifact;
        for (int i = 0; i < program_argc; i++)
            run_argv[3 + i] = argv[opts.arg_start + i];
        status = cfpkg_run_process(run_argv);
        free(run_argv);
        free(artifact);
        free(cfabric_path);
        free_loaded(&pkg);
        return status;
    }
    if (!strcmp(backend, "verilog")) {
        errorf("target '%s' produces Verilog RTL and cannot be run directly",
               target->name);
        free(artifact);
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    run_argv = (char **)calloc((size_t)program_argc + 2, sizeof(*run_argv));
    if (!run_argv) {
        errorf("out of memory");
        free(artifact);
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    run_argv[0] = artifact;
    for (int i = 0; i < program_argc; i++)
        run_argv[i + 1] = argv[opts.arg_start + i];
    run_argv[program_argc + 1] = NULL;
    status = cfpkg_run_process(run_argv);
    free(run_argv);
    free(artifact);
    free(cfabric_path);
    free_loaded(&pkg);
    return status;
}

int cfpkg_cmd_check(int argc, char **argv, const char *argv0) {
    BuildOptions opts;
    char error[512];
    if (parse_build_options(argc, argv, 0, &opts, error, sizeof(error)) != 0) {
        errorf("%s", error);
        return 2;
    }
    if (opts.help) {
        fputs(check_help, stdout);
        return 0;
    }
    LoadedPackage pkg;
    CfPkgProfile profile;
    const CfPkgTarget *target = NULL;
    FeatureSet features;
    char *cfabric_path = NULL;
    int status = prepare_build(&opts, argv0, &pkg, &profile, &target,
                               &features, &cfabric_path);
    if (status != 0) return status;
    status = do_build(pkg.manifest, &profile, &pkg.graph, target, &features,
                      cfabric_path, 1, 0, NULL);
    free(cfabric_path);
    free_loaded(&pkg);
    return status;
}

int cfpkg_cmd_test(int argc, char **argv, const char *argv0) {
    BuildOptions opts;
    char error[512];
    if (parse_build_options(argc, argv, 0, &opts, error, sizeof(error)) != 0) {
        errorf("%s", error);
        return 2;
    }
    if (opts.help) {
        fputs(test_help, stdout);
        return 0;
    }
    LoadedPackage pkg;
    CfPkgProfile profile;
    const CfPkgTarget *target = NULL;
    FeatureSet features;
    char *cfabric_path = NULL;
    int status = prepare_build(&opts, argv0, &pkg, &profile, &target,
                               &features, &cfabric_path);
    if (status != 0) return status;
    const char *backend = target->backend ? target->backend : "native";
    if (strcmp(backend, "native") != 0) {
        errorf("cfpkg test only supports native targets (target '%s' uses %s)",
               target->name, backend);
        free(cfabric_path);
        free_loaded(&pkg);
        return 2;
    }
    char *artifact = NULL;
    status = do_build(pkg.manifest, &profile, &pkg.graph, target, &features,
                      cfabric_path, 0, 1, &artifact);
    free(cfabric_path);
    free_loaded(&pkg);
    if (status != 0) return status;

    char *list_argv[] = {artifact, (char *)"--list", NULL};
    char *listing = NULL;
    size_t listing_len = 0;
    status = cfpkg_run_capture(list_argv, &listing, &listing_len);
    if (status != 0) {
        errorf("test binary failed to list tests (exit %d)", status);
        free(listing);
        free(artifact);
        return 1;
    }
    char *names[256];
    size_t name_count = 0;
    char *cursor = listing;
    while (cursor && *cursor && name_count < 256) {
        char *line = cursor;
        char *nl = strchr(cursor, '\n');
        if (nl) {
            *nl = '\0';
            cursor = nl + 1;
        } else {
            cursor = NULL;
        }
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' '))
            line[--len] = '\0';
        if (!len) continue;
        names[name_count] = (char *)malloc(len + 1);
        if (!names[name_count]) {
            errorf("out of memory");
            for (size_t i = 0; i < name_count; i++) free(names[i]);
            free(listing);
            free(artifact);
            return 1;
        }
        memcpy(names[name_count], line, len + 1);
        name_count++;
    }
    free(listing);

    size_t passed = 0;
    size_t failed = 0;
    printf("running %zu test%s\n", name_count, name_count == 1 ? "" : "s");
    for (size_t i = 0; i < name_count; i++) {
        char *test_argv[] = {artifact, names[i], NULL};
        int rc = cfpkg_run_process(test_argv);
        if (rc == 0) {
            printf("test %s ... ok\n", names[i]);
            passed++;
        } else {
            printf("test %s ... FAILED (exit %d)\n", names[i], rc);
            failed++;
        }
        fflush(stdout);
        free(names[i]);
    }
    free(artifact);
    if (failed) {
        printf("test result: FAILED. %zu passed; %zu failed\n", passed, failed);
        return 1;
    }
    printf("test result: ok. %zu passed; 0 failed\n", passed);
    return 0;
}

int cfpkg_cmd_clean(int argc, char **argv) {
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            fputs(clean_help, stdout);
            return 0;
        }
        errorf("unexpected argument '%s'", arg);
        return 2;
    }
    char error[512];
    char *root = cfpkg_find_package_root(error, sizeof(error));
    if (!root) {
        errorf("%s", error);
        return 1;
    }
    char *target = join_path(root, "target");
    if (!target) {
        errorf("out of memory");
        free(root);
        return 1;
    }
    int status = cfpkg_remove_tree(target, error, sizeof(error));
    if (status != 0) errorf("%s", error);
    free(target);
    free(root);
    return status != 0 ? 1 : 0;
}
