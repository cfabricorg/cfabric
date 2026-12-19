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

static int rust_validate(const CfPkgManifest *manifest, char *error,
                         size_t error_size) {
    if (strcmp(manifest->kind, "bin") != 0) {
        if (error && error_size)
            snprintf(error, error_size,
                     "cannot build a library package as the root yet (use it as a path dependency)");
        return -1;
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

static int rust_build(const CfPkgManifest *manifest, const CfPkgProfile *profile,
                      const CfPkgPackageGraph *graph,
                      const char *cfabric_path, const char *output_path,
                      char *error, size_t error_size) {
    char graph_path[512];
    graph_path[0] = '\0';
    int use_graph = graph && graph->node_count > 0;
    if (use_graph) {
        if (cfpkg_mkdir_p("target/cfg", error, error_size) != 0) return 1;
        snprintf(graph_path, sizeof(graph_path), "target/cfg/rust-crates.txt");
        if (write_crate_graph(graph, graph_path, error, error_size) != 0)
            return 1;
    }

    size_t capacity = 10 + profile->flag_count;
    char **argv = (char **)calloc(capacity, sizeof(*argv));
    if (!argv) {
        if (error && error_size) snprintf(error, error_size, "out of memory");
        return 1;
    }
    size_t argc = 0;
    argv[argc++] = (char *)cfabric_path;
    if (profile->debug) argv[argc++] = (char *)"-g";
    for (size_t i = 0; i < profile->flag_count; i++)
        argv[argc++] = profile->flags[i];
    if (use_graph) {
        argv[argc++] = (char *)"--crate-graph";
        argv[argc++] = graph_path;
    }
    argv[argc++] = (char *)"-o";
    argv[argc++] = (char *)output_path;
    argv[argc++] = manifest->bin_path;
    argv[argc] = NULL;

    int status = cfpkg_run_process(argv);
    free(argv);
    if (status < 0) {
        if (error && error_size)
            snprintf(error, error_size, "failed to start cfabric");
        return 1;
    }
    if (status != 0) return status;
    if (!cfpkg_is_regular_file(output_path)) {
        if (error && error_size)
            snprintf(error, error_size,
                     "cfabric reported success but did not produce '%s'",
                     output_path);
        return 1;
    }
    return 0;
}

const CfPkgProvider cfpkg_provider_rust = {
    .language = "rust",
    .description = "Rust frontend (whole-graph single TU)",
    .validate = rust_validate,
    .build = rust_build,
};
