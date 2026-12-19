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

static int do_build(const CfPkgManifest *manifest,
                    const CfPkgProfile *profile,
                    const CfPkgPackageGraph *graph, const char *cfabric_path,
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
    if (provider->validate(manifest, error, sizeof(error)) != 0) {
        errorf("%s", error[0] ? error : "manifest validation failed");
        return 1;
    }
    if (!cfpkg_is_regular_file(manifest->bin_path)) {
        errorf("source file '%s' not found", manifest->bin_path);
        return 1;
    }
    size_t dir_len = strlen("target/host//bin") + strlen(profile->name) + 1;
    char *bin_dir = (char *)malloc(dir_len);
    if (!bin_dir) {
        errorf("out of memory");
        return 1;
    }
    snprintf(bin_dir, dir_len, "target/host/%s/bin", profile->name);
    if (cfpkg_mkdir_p(bin_dir, error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(bin_dir);
        return 1;
    }
    char *artifact = join_path(bin_dir, manifest->bin_name);
    if (!artifact) {
        errorf("out of memory");
        free(bin_dir);
        return 1;
    }
    fprintf(stderr, "   Compiling %s v%s (%s)\n", manifest->name,
            manifest->version, profile->name);
    int status = provider->build(manifest, profile, graph, cfabric_path,
                                 artifact, error, sizeof(error));
    if (status != 0) {
        if (error[0]) errorf("%s", error);
        free(bin_dir);
        free(artifact);
        return status;
    }
    free(bin_dir);
    if (artifact_out)
        *artifact_out = artifact;
    else
        free(artifact);
    return 0;
}

static int prepare_build(const BuildOptions *opts, const char *argv0,
                         LoadedPackage *pkg, CfPkgProfile *profile,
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
    *cfabric_path = cfpkg_find_cfabric(opts->cfabric, argv0, error,
                                       sizeof(error));
    if (!*cfabric_path) {
        errorf("%s", error);
        free_loaded(pkg);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* build / run / clean                                                 */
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
    if (strcmp(opts.target, "host") != 0) {
        errorf("unknown target '%s' (available: host)", opts.target);
        return 2;
    }
    LoadedPackage pkg;
    CfPkgProfile profile;
    char *cfabric_path = NULL;
    int status = prepare_build(&opts, argv0, &pkg, &profile, &cfabric_path);
    if (status != 0) return status;
    status = do_build(pkg.manifest, &profile, &pkg.graph, cfabric_path, NULL);
    free(cfabric_path);
    free_loaded(&pkg);
    return status;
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
    if (strcmp(opts.target, "host") != 0) {
        errorf("unknown target '%s' (available: host)", opts.target);
        return 2;
    }
    LoadedPackage pkg;
    CfPkgProfile profile;
    char *cfabric_path = NULL;
    int status = prepare_build(&opts, argv0, &pkg, &profile, &cfabric_path);
    if (status != 0) return status;
    char *artifact = NULL;
    status = do_build(pkg.manifest, &profile, &pkg.graph, cfabric_path,
                      &artifact);
    free(cfabric_path);
    free_loaded(&pkg);
    if (status != 0) return status;

    int program_argc = argc - opts.arg_start;
    char **run_argv = (char **)calloc((size_t)program_argc + 2,
                                      sizeof(*run_argv));
    if (!run_argv) {
        errorf("out of memory");
        free(artifact);
        return 1;
    }
    run_argv[0] = artifact;
    for (int i = 0; i < program_argc; i++)
        run_argv[i + 1] = argv[opts.arg_start + i];
    run_argv[program_argc + 1] = NULL;
    status = cfpkg_run_process(run_argv);
    free(run_argv);
    free(artifact);
    return status;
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
