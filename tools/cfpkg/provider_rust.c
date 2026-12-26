#define _POSIX_C_SOURCE 200809L

#include "provider_rust.h"

#include "manifest.h"
#include "util.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    int failed;
} TextBuf;

static void text_append(TextBuf *buf, const char *fmt, ...) {
    if (buf->failed) return;
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed < 0) {
        buf->failed = 1;
        va_end(args);
        return;
    }
    size_t need = buf->length + (size_t)needed + 1;
    if (need > buf->capacity) {
        size_t cap = buf->capacity ? buf->capacity : 256;
        while (cap < need) cap *= 2;
        char *grown = (char *)realloc(buf->data, cap);
        if (!grown) {
            buf->failed = 1;
            va_end(args);
            return;
        }
        buf->data = grown;
        buf->capacity = cap;
    }
    vsnprintf(buf->data + buf->length, buf->capacity - buf->length, fmt, args);
    buf->length += (size_t)needed;
    va_end(args);
}

static int rust_validate(const CfPkgManifest *manifest, int test_mode,
                         char *error, size_t error_size) {
    if (!test_mode && !manifest->has_lib && manifest->bin_count == 0) {
        if (error && error_size)
            snprintf(error, error_size, "no Rust targets to build");
        return -1;
    }
    return 0;
}

/* An explicit source sysroot replaces the virtual crates. Only include
 * layers present in the tree, in dependency order. */
static int append_sysroot(TextBuf *buf, const CfPkgPackageGraph *graph,
                          char *error, size_t error_size) {
    const char *root = getenv("CFABRIC_RUST_SRC");
    if (!root || !*root) return 0;
    if (*root != '/' || strpbrk(root, "\r\n")) {
        snprintf(error, error_size, "CFABRIC_RUST_SRC must be an absolute library directory");
        return -1;
    }
    const char *names[] = {"core", "alloc", "std"};
    for (size_t i = 0; i < 3; i++) {
        char path[CFPKG_PATH_MAX];
        int n = snprintf(path, sizeof(path), "%s/%s/src/lib.rs", root, names[i]);
        if (n < 0 || (size_t)n >= sizeof(path)) {
            snprintf(error, error_size, "Rust source path too long");
            return -1;
        }
        if (!cfpkg_is_regular_file(path)) {
            if (i > 0) break;
            snprintf(error, error_size, "missing Rust core source: %s", path);
            return -1;
        }
        /* These sources are dependencies of std, not direct dependencies
         * of every application. Keep core-only source trees independent. */
        if (!strcmp(names[i], "std")) {
            static const struct { const char *name, *dir; } support[] = {
                {"libc", "libc"}, {"unwind", "unwind"}, {"cfg_if", "cfg-if"},
                {"std_detect", "std_detect"}, {"hashbrown", "hashbrown"},
                {"rustc_demangle", "rustc-demangle"}
            };
            int have_libc = 0;
            for (size_t j = 0; j < sizeof(support) / sizeof(support[0]); j++) {
                char source[CFPKG_PATH_MAX];
                int size = snprintf(source, sizeof(source), "%s/%s/src/lib.rs", root, support[j].dir);
                if (size < 0 || (size_t)size >= sizeof(source)) {
                    snprintf(error, error_size, "Rust source path too long");
                    return -1;
                }
                if (!cfpkg_is_regular_file(source)) continue;
                for (size_t k = 0; k < graph->node_count; k++) {
                    if (!strcmp(graph->nodes[k].crate_name, support[j].name)) {
                        snprintf(error, error_size, "duplicate sysroot crate '%s'", support[j].name);
                        return -1;
                    }
                }
                text_append(buf, "crate %s %s\n", support[j].name, source);
                text_append(buf, "dep %s core\n", support[j].name);
                text_append(buf, "dep std %s\n", support[j].name);
                if (!strcmp(support[j].name, "libc")) have_libc = 1;
                else if (have_libc && !strcmp(support[j].name, "unwind"))
                    text_append(buf, "dep unwind libc\n");
                else if (!strcmp(support[j].name, "hashbrown"))
                    text_append(buf, "dep hashbrown alloc\n");
                else if (!strcmp(support[j].name, "std_detect")) {
                    text_append(buf, "dep std_detect alloc\n");
                    if (have_libc) text_append(buf, "dep std_detect libc\n");
                }
            }
        }
        text_append(buf, "crate %s %s\n", names[i], path);
        if (!strcmp(names[i], "std"))
            text_append(buf, "cfg std backtrace_in_libstd\n");
        for (size_t j = 0; j < i; j++)
            text_append(buf, "dep %s %s\n", names[i], names[j]);
        for (size_t j = 0; j < graph->node_count; j++) {
            const char *name = graph->nodes[j].crate_name;
            if (!strcmp(name, names[i])) {
                snprintf(error, error_size, "duplicate sysroot crate '%s'", name);
                return -1;
            }
            text_append(buf, "dep %s %s\n", name, names[i]);
        }
    }
    return 0;
}

static int write_crate_graph(const CfPkgPackageGraph *graph,
                             const char *path, char *error,
                             size_t error_size) {
    TextBuf buf;
    memset(&buf, 0, sizeof(buf));
    if (graph->root_index >= graph->node_count) {
        snprintf(error, error_size, "invalid package graph");
        return -1;
    }
    const CfPkgPackageNode *root = &graph->nodes[graph->root_index];
    text_append(&buf, "root %s\n", root->crate_name);
    for (size_t i = 0; i < graph->node_count && !buf.failed; i++) {
        const CfPkgPackageNode *node = &graph->nodes[i];
        text_append(&buf, "crate %s %s\n", node->crate_name, node->source_path);
    }
    for (size_t i = 0; i < graph->node_count && !buf.failed; i++) {
        const CfPkgPackageNode *node = &graph->nodes[i];
        for (size_t j = 0; j < node->dep_count; j++)
            text_append(&buf, "dep %s %s\n", node->crate_name,
                        node->dep_names[j]);
    }
    if (append_sysroot(&buf, graph, error, error_size) != 0) {
        free(buf.data);
        return -1;
    }
    if (buf.failed) {
        free(buf.data);
        snprintf(error, error_size, "out of memory writing crate graph");
        return -1;
    }
    if (cfpkg_write_file(path, buf.data ? buf.data : "", buf.length, error,
                         error_size) != 0) {
        free(buf.data);
        return -1;
    }
    free(buf.data);
    return 0;
}

static int rust_build(const CfPkgBuildRequest *request, char *error,
                      size_t error_size) {
    const CfPkgManifest *manifest = request->manifest;
    const CfPkgProfile *profile = request->profile;
    const CfPkgPackageGraph *graph = request->graph;
    const CfPkgTarget *target = request->target;
    const char *backend = target && target->backend ? target->backend : "native";
    int test_mode = request->test_mode;

    const char *base = request->target_dir ? request->target_dir : "target";
    /* Fixed buffers: the target directory is user input, so it must not decide
     * a stack frame size.  An over-long path is an error. */
    char graph_path[CFPKG_PATH_MAX];
    int use_graph = graph && graph->node_count > 0;
    if (use_graph) {
        char cfg_dir[CFPKG_PATH_MAX];
        if ((size_t)snprintf(cfg_dir, sizeof(cfg_dir), "%s/cfg", base) >= sizeof(cfg_dir) ||
            (size_t)snprintf(graph_path, sizeof(graph_path), "%s/cfg/rust-crates.txt", base) >=
                sizeof(graph_path)) {
            if (error && error_size) snprintf(error, error_size, "target directory path is too long");
            return 1;
        }
        if (cfpkg_mkdir_p(cfg_dir, error, error_size) != 0) return 1;
        if (write_crate_graph(graph, graph_path, error, error_size) != 0)
            return 1;
    }

    size_t feature_count = request->feature_count;
    char **feature_args = feature_count
                              ? (char **)calloc(feature_count, sizeof(*feature_args))
                              : NULL;
    if (feature_count && !feature_args) {
        if (error && error_size) snprintf(error, error_size, "out of memory");
        return 1;
    }
    for (size_t i = 0; i < feature_count; i++) {
        const char *name = request->features[i];
        size_t need = strlen(name) + 16;
        feature_args[i] = (char *)malloc(need);
        if (!feature_args[i]) {
            for (size_t j = 0; j < i; j++) free(feature_args[j]);
            free(feature_args);
            if (error && error_size) snprintf(error, error_size, "out of memory");
            return 1;
        }
        snprintf(feature_args[i], need, "feature=\"%s\"", name);
    }

    size_t target_flags = target ? target->flag_count : 0;
    size_t extra_cfgs = request->extra_cfg_count;
    size_t capacity = 16 + profile->flag_count + target_flags +
                      feature_count * 2 + extra_cfgs * 2;
    char **argv = (char **)calloc(capacity, sizeof(*argv));
    if (!argv) {
        for (size_t i = 0; i < feature_count; i++) free(feature_args[i]);
        free(feature_args);
        if (error && error_size) snprintf(error, error_size, "out of memory");
        return 1;
    }
    size_t argc = 0;
    argv[argc++] = (char *)request->cfabric_path;
    if (profile->debug && !request->check_only &&
        !strcmp(backend, "native"))
        argv[argc++] = (char *)"-g";
    for (size_t i = 0; i < profile->flag_count; i++)
        argv[argc++] = profile->flags[i];
    for (size_t i = 0; i < target_flags; i++)
        argv[argc++] = target->flags[i];
    for (size_t i = 0; i < feature_count; i++) {
        argv[argc++] = (char *)"--cfg";
        argv[argc++] = feature_args[i];
    }
    for (size_t i = 0; i < extra_cfgs; i++) {
        argv[argc++] = (char *)"--cfg";
        argv[argc++] = (char *)request->extra_cfgs[i];
    }
    if (use_graph) {
        argv[argc++] = (char *)"--crate-graph";
        argv[argc++] = graph_path;
    }
    if (test_mode) argv[argc++] = (char *)"--rust-test";
    if (request->check_only) {
        argv[argc++] = (char *)"--emit-only";
    } else if (!request->test_mode) {
        if (request->build_kind && !strcmp(request->build_kind, "lib"))
            argv[argc++] = (char *)"-c";
        else if (!strcmp(backend, "wasm")) argv[argc++] = (char *)"--wasm";
        else if (!strcmp(backend, "verilog")) argv[argc++] = (char *)"--verilog";
    }
    if (!request->check_only) {
        argv[argc++] = (char *)"-o";
        argv[argc++] = (char *)request->output_path;
    }
    if (request->build_path)
        argv[argc++] = (char *)request->build_path;
    else if (request->build_kind && !strcmp(request->build_kind, "lib"))
        argv[argc++] = manifest->lib_path;
    else
        argv[argc++] = manifest->bin_path;
    argv[argc] = NULL;

    size_t env_count = request->env_count;
    char **saved_env = NULL;
    if (env_count) {
        saved_env = (char **)calloc(env_count, sizeof(*saved_env));
        if (!saved_env) {
            free(argv);
            for (size_t i = 0; i < feature_count; i++) free(feature_args[i]);
            free(feature_args);
            if (error && error_size) snprintf(error, error_size, "out of memory");
            return 1;
        }
        for (size_t i = 0; i < env_count; i++) {
            const char *old_value = getenv(request->env_names[i]);
            if (old_value) {
                size_t len = strlen(old_value);
                saved_env[i] = (char *)malloc(len + 1);
                if (saved_env[i]) memcpy(saved_env[i], old_value, len + 1);
            }
            if (request->env_values[i])
                setenv(request->env_names[i], request->env_values[i], 1);
        }
    }
    int status = cfpkg_run_process(argv);
    for (size_t i = env_count; i-- > 0;) {
        if (saved_env[i]) {
            setenv(request->env_names[i], saved_env[i], 1);
            free(saved_env[i]);
        } else {
            unsetenv(request->env_names[i]);
        }
    }
    free(saved_env);
    free(argv);
    for (size_t i = 0; i < feature_count; i++) free(feature_args[i]);
    free(feature_args);
    if (status < 0) {
        if (error && error_size)
            snprintf(error, error_size, "failed to start cfabric");
        return 1;
    }
    if (status != 0) return status;
    if (!request->check_only && !cfpkg_is_regular_file(request->output_path)) {
        if (error && error_size)
            snprintf(error, error_size,
                     "cfabric reported success but did not produce '%s'",
                     request->output_path);
        return 1;
    }
    return 0;
}

const CfPkgProvider cfpkg_provider_rust = {
    .language = "rust",
    .description = "Rust frontend (whole-graph single TU)",
    .source_ext = ".rs",
    .default_bin_path = "src/main.rs",
    .default_lib_path = "src/lib.rs",
    .default_bin_dir = "src/bin",
    .build_script_name = "build.rs",
    .bin_template =
        "fn main() -> i32 {\n"
        "    println!(\"Hello, world!\");\n"
        "    0\n"
        "}\n",
    .lib_template =
        "pub fn add(left: i32, right: i32) -> i32 {\n"
        "    left + right\n"
        "}\n"
        "\n"
        "#[test]\n"
        "fn it_works() {\n"
        "    assert_eq!(add(2, 2), 4);\n"
        "}\n",
    .native_lib_object = 1,
    .validate = rust_validate,
    .build = rust_build,
};
