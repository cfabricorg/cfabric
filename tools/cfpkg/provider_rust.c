#define _POSIX_C_SOURCE 200809L

#include "provider_rust.h"

#include "manifest.h"
#include "sha256.h"
#include "util.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
extern int _putenv_s(const char *, const char *);
#define setenv(name, value, overwrite) _putenv_s(name, value)
#define unsetenv(name) _putenv_s(name, "")
#endif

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

static char *dup_cstr(const char *text) {
    size_t length = strlen(text);
    char *copy = (char *)malloc(length + 1);
    if (!copy) return NULL;
    memcpy(copy, text, length + 1);
    return copy;
}

static void text_append_hex(TextBuf *buf, const char *text) {
    if (!text) text = "";
    for (const unsigned char *p = (const unsigned char *)text; *p && !buf->failed; p++)
        text_append(buf, "%02x", (unsigned)*p);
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
                             const CfPkgBuildRequest *request,
                             const char *lower_crate, const char *path,
                             char *error, size_t error_size) {
    TextBuf buf;
    memset(&buf, 0, sizeof(buf));
    if (graph->root_index >= graph->node_count) {
        snprintf(error, error_size, "invalid package graph");
        return -1;
    }
    const CfPkgPackageNode *root = &graph->nodes[graph->root_index];
    text_append(&buf, "root %s\n", root->crate_name);
    if (lower_crate && lower_crate[0] && !buf.failed)
        text_append(&buf, "lower %s\n", lower_crate);
    for (size_t i = 0; i < request->trusted_crate_count && !buf.failed; i++)
        text_append(&buf, "trusted %s\n", request->trusted_crates[i]);
    if (request->check_status_path && request->check_status_path[0] &&
        !buf.failed)
        text_append(&buf, "status %s\n", request->check_status_path);
    for (size_t i = 0; i < request->env_count && !buf.failed; i++) {
        const char *owner = request->env_crates ? request->env_crates[i] : NULL;
        if (!owner || !owner[0]) owner = root->crate_name;
        text_append(&buf, "env %s ", owner);
        text_append_hex(&buf, request->env_names[i]);
        text_append(&buf, " ");
        text_append_hex(&buf, request->env_values[i]);
        text_append(&buf, "\n");
    }
    for (size_t i = 0; i < graph->node_count && !buf.failed; i++) {
        const CfPkgPackageNode *node = &graph->nodes[i];
        text_append(&buf, "crate %s %s\n", node->crate_name, node->source_path);
    }
    for (size_t i = 0; i < graph->proc_macro_count && !buf.failed; i++)
        text_append(&buf, "proc-macro %s\n", graph->proc_macro_names[i]);
    for (size_t i = 0; i < graph->node_count && !buf.failed; i++) {
        const CfPkgPackageNode *node = &graph->nodes[i];
        for (size_t f = 0; f < node->feature_count && !buf.failed; f++)
            text_append(&buf, "cfg %s feature=\"%s\"\n", node->crate_name,
                        node->features[f]);
        for (size_t c = 0; c < request->extra_cfg_count && !buf.failed; c++) {
            const char *owner = request->extra_cfg_crates
                                    ? request->extra_cfg_crates[c] : NULL;
            if (owner && !strcmp(owner, node->crate_name))
                text_append(&buf, "cfg %s %s\n", node->crate_name,
                            request->extra_cfgs[c]);
        }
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

static int run_with_request_env(char *const argv[],
                                const CfPkgBuildRequest *request) {
    const char *old_depfile = getenv("CF_RUST_ENV_DEPFILE");
    char *saved_depfile = old_depfile ? dup_cstr(old_depfile) : NULL;
    if (request->rust_env_depfile && request->rust_env_depfile[0])
        setenv("CF_RUST_ENV_DEPFILE", request->rust_env_depfile, 1);
    else
        unsetenv("CF_RUST_ENV_DEPFILE");
    size_t env_count = request->env_count;
    char **saved_env = NULL;
    if (env_count) {
        saved_env = (char **)calloc(env_count, sizeof(*saved_env));
        if (!saved_env) return 1;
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
    if (saved_depfile) {
        setenv("CF_RUST_ENV_DEPFILE", saved_depfile, 1);
        free(saved_depfile);
    } else if (old_depfile) {
        setenv("CF_RUST_ENV_DEPFILE", old_depfile, 1);
    } else {
        unsetenv("CF_RUST_ENV_DEPFILE");
    }
    return status;
}

static size_t append_compile_flags(char **argv, size_t argc,
                                   const CfPkgBuildRequest *request,
                                   const CfPkgProfile *profile,
                                   const CfPkgTarget *target,
                                   char **feature_args) {
    const char *backend = target && target->backend ? target->backend : "native";
    if (profile->debug && !request->check_only && !strcmp(backend, "native"))
        argv[argc++] = (char *)"-g";
    for (size_t i = 0; i < profile->flag_count; i++)
        argv[argc++] = profile->flags[i];
    if (target) {
        for (size_t i = 0; i < target->flag_count; i++)
            argv[argc++] = target->flags[i];
    }
    (void)feature_args;
    return argc;
}

static size_t append_check_flags(char **argv, size_t argc,
                                 const CfPkgBuildRequest *request,
                                 char *max_errors_buf,
                                 size_t max_errors_buf_size) {
    if (request->check_stop_after && request->check_stop_after[0]) {
        argv[argc++] = (char *)"--stop-after";
        argv[argc++] = (char *)request->check_stop_after;
    }
    if (request->diag_format && request->diag_format[0]) {
        argv[argc++] = (char *)"--diag-format";
        argv[argc++] = (char *)request->diag_format;
    }
    if (request->filter_file && request->filter_file[0]) {
        argv[argc++] = (char *)"--filter-file";
        argv[argc++] = (char *)request->filter_file;
    }
    if (request->filter_unit && request->filter_unit[0]) {
        argv[argc++] = (char *)"--filter-unit";
        argv[argc++] = (char *)request->filter_unit;
    }
    if (request->filter_symbol && request->filter_symbol[0]) {
        argv[argc++] = (char *)"--filter-symbol";
        argv[argc++] = (char *)request->filter_symbol;
    }
    if (request->max_errors > 1 && max_errors_buf && max_errors_buf_size) {
        snprintf(max_errors_buf, max_errors_buf_size, "%d", request->max_errors);
        argv[argc++] = (char *)"--max-errors";
        argv[argc++] = max_errors_buf;
    }
    if (request->recover_check) argv[argc++] = (char *)"--recover-check";
    return argc;
}

static int rust_cache_disabled(void) {
    const char *value = getenv("CFPKG_NO_CACHE");
    return value && *value && strcmp(value, "0") != 0;
}

static void cache_hash_kv(CfPkgSha256 *ctx, const char *key,
                          const char *value) {
    size_t key_len = strlen(key);
    size_t value_len = strlen(value);
    cfpkg_sha256_update(ctx, key, key_len);
    cfpkg_sha256_update(ctx, "\0", 1);
    cfpkg_sha256_update(ctx, value, value_len);
    cfpkg_sha256_update(ctx, "\0", 1);
}

static void compute_graph_hash(const CfPkgPackageGraph *graph, char out[65]) {
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    cache_hash_kv(&ctx, "format", "cfpkg-rust-object-graph-v1");
    if (graph->root_index < graph->node_count)
        cache_hash_kv(&ctx, "root", graph->nodes[graph->root_index].crate_name);
    for (size_t i = 0; i < graph->node_count; i++) {
        const CfPkgPackageNode *node = &graph->nodes[i];
        cache_hash_kv(&ctx, "crate", node->crate_name);
        cache_hash_kv(&ctx, "source", node->source_path);
        for (size_t j = 0; j < node->dep_count; j++)
            cache_hash_kv(&ctx, "dep", node->dep_names[j]);
    }
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, out);
}

static int cmp_cstr_ptrs(const void *left, const void *right) {
    const char *const *a = (const char *const *)left;
    const char *const *b = (const char *const *)right;
    return strcmp(*a, *b);
}

static int compute_object_cache_key(const CfPkgBuildRequest *request,
                                    size_t node_index,
                                    int part_index, int part_count,
                                    const char *graph_hash,
                                    char out[65]) {
    if (!request->node_hashes) return -1;
    const CfPkgProfile *profile = request->profile;
    const CfPkgTarget *target = request->target;
    const CfPkgPackageGraph *graph = request->graph;
    const CfPkgPackageNode *node = &graph->nodes[node_index];
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    cache_hash_kv(&ctx, "format", "cfpkg-rust-object-v1");
    cache_hash_kv(&ctx, "crate", node->crate_name);
    if (part_count > 1) {
        char part_text[32];
        snprintf(part_text, sizeof(part_text), "%d/%d", part_index, part_count);
        cache_hash_kv(&ctx, "part", part_text);
    }
    cache_hash_kv(&ctx, "node_hash", request->node_hashes[node_index]);
    cache_hash_kv(&ctx, "graph_hash", graph_hash);
    cache_hash_kv(&ctx, "cfabric_hash", request->cfabric_hash);
    cache_hash_kv(&ctx, "profile", profile ? profile->name : "");
    cache_hash_kv(&ctx, "profile_debug",
                  profile && profile->debug ? "1" : "0");
    cache_hash_kv(&ctx, "target", target && target->name ? target->name : "");
    cache_hash_kv(&ctx, "backend", target && target->backend ? target->backend : "native");
    if (profile) {
        for (size_t i = 0; i < profile->flag_count; i++)
            cache_hash_kv(&ctx, "profile_flag", profile->flags[i]);
    }
    if (target) {
        for (size_t i = 0; i < target->flag_count; i++)
            cache_hash_kv(&ctx, "target_flag", target->flags[i]);
    }
    if (request->feature_count) {
        const char **features = (const char **)malloc(
            request->feature_count * sizeof(*features));
        if (!features) return -1;
        for (size_t i = 0; i < request->feature_count; i++)
            features[i] = request->features[i];
        qsort(features, request->feature_count, sizeof(*features),
              cmp_cstr_ptrs);
        for (size_t i = 0; i < request->feature_count; i++)
            cache_hash_kv(&ctx, "feature", features[i]);
        free(features);
    }
    if (request->extra_cfg_count) {
        const char **cfgs = (const char **)malloc(
            request->extra_cfg_count * sizeof(*cfgs));
        if (!cfgs) return -1;
        for (size_t i = 0; i < request->extra_cfg_count; i++)
            cfgs[i] = request->extra_cfgs[i];
        qsort(cfgs, request->extra_cfg_count, sizeof(*cfgs), cmp_cstr_ptrs);
        for (size_t i = 0; i < request->extra_cfg_count; i++)
            cache_hash_kv(&ctx, "cfg", cfgs[i]);
        free(cfgs);
    }
    for (size_t i = 0; i < request->env_count; i++) {
        cache_hash_kv(&ctx, "env_name", request->env_names[i]);
        cache_hash_kv(&ctx, "env_value",
                      request->env_values[i] ? request->env_values[i] : "");
    }
    for (size_t i = 0; i < request->env_dep_count; i++) {
        cache_hash_kv(&ctx, "env_dep_name", request->env_dep_names[i]);
        cache_hash_kv(&ctx, "env_dep_hash", request->env_dep_hashes[i]);
    }
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, out);
    return 0;
}

static int fingerprint_matches(const char *path, const char *key) {
    char *data = NULL;
    size_t length = 0;
    char error[128];
    if (cfpkg_read_file(path, &data, &length, error, sizeof(error)) != 0)
        return 0;
    while (length > 0 && (data[length - 1] == '\n' ||
                          data[length - 1] == '\r' ||
                          data[length - 1] == ' ' ||
                          data[length - 1] == '\t'))
        length--;
    size_t key_len = strlen(key);
    int match = length == key_len && memcmp(data, key, key_len) == 0;
    free(data);
    return match;
}

static size_t find_graph_node(const CfPkgPackageGraph *graph,
                              const char *crate_name) {
    for (size_t i = 0; i < graph->node_count; i++)
        if (!strcmp(graph->nodes[i].crate_name, crate_name)) return i;
    return graph->node_count;
}

/* Dependencies must be compiled before their dependents so partial builds
 * still populate the cache for the dependency closure. */
static int build_compile_order(const CfPkgPackageGraph *graph,
                               size_t *order) {
    size_t count = graph->node_count;
    int *done = (int *)calloc(count ? count : 1, sizeof(*done));
    if (!done) return -1;
    size_t produced = 0;
    while (produced < count) {
        int progress = 0;
        for (size_t i = 0; i < count; i++) {
            if (done[i]) continue;
            const CfPkgPackageNode *node = &graph->nodes[i];
            int ready = 1;
            for (size_t j = 0; j < node->dep_count; j++) {
                size_t dep = find_graph_node(graph, node->dep_names[j]);
                if (dep < count && dep != i && !done[dep]) {
                    ready = 0;
                    break;
                }
            }
            if (!ready) continue;
            order[produced++] = i;
            done[i] = 1;
            progress = 1;
        }
        if (!progress) {
            for (size_t i = 0; i < count; i++)
                if (!done[i]) {
                    order[produced++] = i;
                    done[i] = 1;
                }
        }
    }
    free(done);
    return 0;
}

#define RUST_MAX_PARTS 8

/* A single crate object has a fixed 16-bit netlist wire space. Very large
 * crates can exceed it even after reachability pruning; in that case the
 * crate is partitioned into several objects with --rust-part and linked
 * together. CFPKG_RUST_PARTS forces a part count for testing. */
static int rust_part_count(void) {
    const char *forced = getenv("CFPKG_RUST_PARTS");
    if (forced && forced[0]) {
        int n = atoi(forced);
        if (n >= 1 && n <= RUST_MAX_PARTS) return n;
    }
    return 1;
}

static int validate_crate_metadata(const char *object_path,
                                   const char *expected_crate,
                                   char *error, size_t error_size) {
    size_t plen = strlen(object_path) + 16;
    char *meta_path = (char *)malloc(plen);
    if (!meta_path) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    snprintf(meta_path, plen, "%s.cfrmeta", object_path);
    char *data = NULL;
    size_t length = 0;
    char read_error[160];
    if (cfpkg_read_file(meta_path, &data, &length, read_error,
                        sizeof(read_error)) != 0) {
        snprintf(error, error_size,
                 "missing Rust library metadata '%s': %s", meta_path,
                 read_error);
        free(meta_path);
        return -1;
    }
    free(meta_path);
    int ok = 0;
    if (!strncmp(data, "cfrmeta 1\n", 10)) {
        const char *line = strstr(data, "\ncrate ");
        if (line) {
            line += 7;
            const char *nl = strchr(line, '\n');
            size_t clen = nl ? (size_t)(nl - line) : strlen(line);
            if (clen == strlen(expected_crate) &&
                !memcmp(line, expected_crate, clen))
                ok = 1;
        }
    }
    free(data);
    if (!ok) {
        snprintf(error, error_size,
                 "invalid Rust library metadata for crate '%s'",
                 expected_crate);
        return -1;
    }
    return 0;
}

/* Compile each crate into its own object with every other crate treated as
 * external. This keeps a large dependency graph from overflowing a single
 * translation unit's core/node limits and gives each crate a stable symbol
 * name derived from the same crate graph. */
static int rust_build_split_objects(const CfPkgBuildRequest *request,
                                    char **feature_args, char *error,
                                    size_t error_size) {
    const CfPkgProfile *profile = request->profile;
    const CfPkgPackageGraph *graph = request->graph;
    const CfPkgTarget *target = request->target;
    const char *base = request->target_dir ? request->target_dir : "target";
    const char *target_name = target && target->name ? target->name : "host";
    char objects_dir[CFPKG_PATH_MAX];
    if ((size_t)snprintf(objects_dir, sizeof(objects_dir),
                         "%s/cfg/objects/%s/%s", base, target_name,
                         profile->name) >= sizeof(objects_dir)) {
        snprintf(error, error_size, "target directory path is too long");
        return 1;
    }
    if (cfpkg_mkdir_p(objects_dir, error, error_size) != 0) return 1;

    size_t capacity = 16 + profile->flag_count +
                      (target ? target->flag_count : 0) +
                      request->feature_count * 2 +
                      request->extra_cfg_count * 2 +
                      graph->node_count * RUST_MAX_PARTS;
    char **argv = (char **)calloc(capacity, sizeof(*argv));
    char **object_paths = (char **)calloc(
        graph->node_count ? graph->node_count * RUST_MAX_PARTS : 1,
        sizeof(*object_paths));
    size_t *object_counts =
        (size_t *)calloc(graph->node_count ? graph->node_count : 1,
                         sizeof(*object_counts));
    size_t *order =
        (size_t *)calloc(graph->node_count ? graph->node_count : 1,
                         sizeof(*order));
    if (!argv || !object_paths || !object_counts || !order ||
        build_compile_order(graph, order) != 0) {
        free(argv);
        free(object_paths);
        free(object_counts);
        free(order);
        snprintf(error, error_size, "out of memory");
        return 1;
    }
    int cache_enabled = !rust_cache_disabled() && request->node_hashes && request->cfabric_hash;
    char graph_hash[65];
    if (cache_enabled) compute_graph_hash(graph, graph_hash);
    int result = 0;
    for (size_t oi = 0; oi < graph->node_count; oi++) {
        size_t i = order[oi];
        const CfPkgPackageNode *node = &graph->nodes[i];
        char graph_path[CFPKG_PATH_MAX];
        if ((size_t)snprintf(graph_path, sizeof(graph_path), "%s/%s.graph",
                             objects_dir, node->crate_name) >= sizeof(graph_path)) {
            snprintf(error, error_size, "object path is too long");
            result = 1;
            break;
        }
        if (write_crate_graph(graph, request, node->crate_name, graph_path,
                              error, error_size) != 0) {
            result = 1;
            break;
        }
        int parts = rust_part_count();
        for (;;) {
            int all_ok = 1;
            for (int part = 0; part < parts; part++) {
                char object_path[CFPKG_PATH_MAX];
                char fingerprint_path[CFPKG_PATH_MAX];
                int written = parts == 1
                    ? snprintf(object_path, sizeof(object_path), "%s/%s.o",
                               objects_dir, node->crate_name)
                    : snprintf(object_path, sizeof(object_path), "%s/%s.p%d.o",
                               objects_dir, node->crate_name, part);
                if (written < 0 || (size_t)written >= sizeof(object_path)) {
                    snprintf(error, error_size, "object path is too long");
                    all_ok = 0;
                    break;
                }
                written = parts == 1
                    ? snprintf(fingerprint_path, sizeof(fingerprint_path),
                               "%s/%s.o.fp", objects_dir, node->crate_name)
                    : snprintf(fingerprint_path, sizeof(fingerprint_path),
                               "%s/%s.p%d.o.fp", objects_dir, node->crate_name,
                               part);
                if (written < 0 || (size_t)written >= sizeof(fingerprint_path)) {
                    snprintf(error, error_size, "object path is too long");
                    all_ok = 0;
                    break;
                }
                char cache_key[65];
                cache_key[0] = '\0';
                int have_key = cache_enabled &&
                    compute_object_cache_key(request, i, part, parts,
                                             graph_hash,
                                             cache_key) == 0;
                if (have_key && cfpkg_is_regular_file(object_path) &&
                    fingerprint_matches(fingerprint_path, cache_key) &&
                    validate_crate_metadata(object_path, node->crate_name,
                                            error, error_size) == 0) {
                    object_paths[i * RUST_MAX_PARTS + part] = dup_cstr(object_path);
                    if (!object_paths[i * RUST_MAX_PARTS + part]) {
                        snprintf(error, error_size, "out of memory");
                        all_ok = 0;
                        break;
                    }
                    continue;
                }
                error[0] = '\0';
                if (have_key) remove(fingerprint_path);
                size_t argc = 0;
                argv[argc++] = (char *)request->cfabric_path;
                argc = append_compile_flags(argv, argc, request, profile, target,
                                            feature_args);
                argv[argc++] = (char *)"--crate-graph";
                argv[argc++] = graph_path;
                char part_arg[48];
                if (parts > 1) {
                    snprintf(part_arg, sizeof(part_arg), "--rust-part=%d/%d",
                             part, parts);
                    argv[argc++] = part_arg;
                }
                argv[argc++] = (char *)"-c";
                argv[argc++] = (char *)"-o";
                argv[argc++] = object_path;
                argv[argc++] = (char *)node->source_path;
                argv[argc] = NULL;
                int status = run_with_request_env(argv, request);
                if (status != 0) {
                    all_ok = 0;
                    break;
                }
                if (!cfpkg_is_regular_file(object_path)) {
                    snprintf(error, error_size,
                             "cfabric reported success but did not produce '%s'",
                             object_path);
                    all_ok = 0;
                    break;
                }
                if (validate_crate_metadata(object_path, node->crate_name,
                                            error, error_size) != 0) {
                    all_ok = 0;
                    break;
                }
                object_paths[i * RUST_MAX_PARTS + part] = dup_cstr(object_path);
                if (!object_paths[i * RUST_MAX_PARTS + part]) {
                    snprintf(error, error_size, "out of memory");
                    all_ok = 0;
                    break;
                }
                if (have_key) {
                    char fp_text[66];
                    snprintf(fp_text, sizeof(fp_text), "%s\n", cache_key);
                    char fp_error[256];
                    fp_error[0] = '\0';
                    if (cfpkg_write_file_atomic(fingerprint_path, fp_text,
                                                strlen(fp_text), fp_error,
                                                sizeof(fp_error)) != 0)
                        fprintf(stderr,
                                "cfpkg: warning: cannot write object cache: %s\n",
                                fp_error);
                }
            }
            if (all_ok) {
                object_counts[i] = (size_t)parts;
                break;
            }
            for (int part = 0; part < parts; part++) {
                free(object_paths[i * RUST_MAX_PARTS + part]);
                object_paths[i * RUST_MAX_PARTS + part] = NULL;
            }
            if (parts >= RUST_MAX_PARTS) {
                result = 1;
                break;
            }
            fprintf(stderr,
                    "cfpkg: note: retrying crate '%s' in %d objects\n",
                    node->crate_name, parts * 2);
            parts *= 2;
            error[0] = '\0';
        }
        if (result != 0) break;
    }
    if (result == 0) {
        size_t argc = 0;
        argv[argc++] = (char *)request->cfabric_path;
        argv[argc++] = (char *)"--rust-core";
        argv[argc++] = (char *)"-o";
        argv[argc++] = (char *)request->output_path;
        for (size_t i = 0; i < graph->node_count; i++)
            for (size_t part = 0; part < object_counts[i]; part++)
                argv[argc++] = object_paths[i * RUST_MAX_PARTS + part];
        argv[argc] = NULL;
        int status = run_with_request_env(argv, request);
        if (status < 0) {
            snprintf(error, error_size, "failed to start cfabric");
            result = 1;
        } else {
            result = status;
        }
    }
    for (size_t i = 0; i < graph->node_count * RUST_MAX_PARTS; i++)
        free(object_paths[i]);
    free(object_paths);
    free(object_counts);
    free(order);
    free(argv);
    return result;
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
        if (request->check_status_path && request->check_status_path[0])
            remove(request->check_status_path);
        if (write_crate_graph(graph, request, NULL, graph_path, error, error_size) != 0)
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

    if (use_graph && !request->check_only && !test_mode && !request->watch &&
        !(request->build_kind && !strcmp(request->build_kind, "lib")) &&
        !strcmp(backend, "native") && graph->node_count > 1) {
        int split_status =
            rust_build_split_objects(request, feature_args, error, error_size);
        for (size_t i = 0; i < feature_count; i++) free(feature_args[i]);
        free(feature_args);
        if (split_status != 0) return split_status;
        if (!cfpkg_is_regular_file(request->output_path)) {
            if (error && error_size)
                snprintf(error, error_size,
                         "cfabric reported success but did not produce '%s'",
                         request->output_path);
            return 1;
        }
        return 0;
    }

    size_t target_flags = target ? target->flag_count : 0;
    size_t extra_cfgs = request->extra_cfg_count;
    size_t capacity = 48 + profile->flag_count + target_flags +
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
    argc = append_compile_flags(argv, argc, request, profile, target,
                                feature_args);
    if (use_graph) {
        argv[argc++] = (char *)"--crate-graph";
        argv[argc++] = graph_path;
    }
    char max_errors_arg[32];
    max_errors_arg[0] = '\0';
    argc = append_check_flags(argv, argc, request, max_errors_arg,
                              sizeof(max_errors_arg));
    if (test_mode) argv[argc++] = (char *)"--rust-test";
    if (request->check_only) {
        argv[argc++] = (char *)"--check-only";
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

    int status = run_with_request_env(argv, request);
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
    if (!request->check_only && !request->test_mode && request->build_kind &&
        !strcmp(request->build_kind, "lib")) {
        const char *expected = manifest->name;
        if (graph && graph->root_index < graph->node_count)
            expected = graph->nodes[graph->root_index].crate_name;
        if (validate_crate_metadata(request->output_path, expected, error,
                                    error_size) != 0)
            return 1;
    }
    return 0;
}

const CfPkgProvider cfpkg_provider_rust = {
    .language = "rust",
    .description = "Rust frontend (whole-graph single TU, per-crate native objects)",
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
