#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "provider_rust.h"

#include "manifest.h"
#include "sha256.h"
#include "util.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
extern int _putenv_s(const char *, const char *);
#define setenv(name, value, overwrite) _putenv_s(name, value)
#define unsetenv(name) _putenv_s(name, "")
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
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

int cfpkg_rust_write_crate_graph(const CfPkgPackageGraph *graph,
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
        if (node->import_len)
            text_append(&buf, "import-name %s %.*s\n", node->crate_name,
                        (int)node->import_len, node->crate_name);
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

static int run_with_request_env_capture(char *const argv[],
                                        const CfPkgBuildRequest *request,
                                        char **output, size_t *length) {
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
    int status = cfpkg_run_process_capture_stderr(argv, output, length);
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

static int rust_failure_is_split_retryable(const char *text, size_t length) {
    if (!text || !length) return 0;
    return strstr(text, "netlist node limit exceeded") != NULL ||
           strstr(text, "label table overflow") != NULL ||
           strstr(text, "too many function pointer signatures") != NULL;
}

static int rust_load_failure(const char *path, const char *key, int *status_out,
                             char **output_out, size_t *length_out) {
    char *data = NULL;
    size_t length = 0;
    char error[128];
    if (cfpkg_read_file(path, &data, &length, error, sizeof(error)) != 0)
        return 0;
    char *nl = (char *)memchr(data, '\n', length);
    const char prefix[] = "cfpkg-fail-v1 ";
    size_t plen = sizeof(prefix) - 1;
    if (!nl || (size_t)(nl - data) <= plen ||
        memcmp(data, prefix, plen) != 0) {
        free(data);
        return 0;
    }
    const char *key_start = data + plen;
    const char *space = (const char *)memchr(key_start, ' ', (size_t)(nl - key_start));
    if (!space) {
        free(data);
        return 0;
    }
    size_t key_len = strlen(key);
    if ((size_t)(space - key_start) != key_len ||
        memcmp(key_start, key, key_len) != 0) {
        free(data);
        return 0;
    }
    char *end = NULL;
    long status = strtol(space + 1, &end, 10);
    if (!end || end != nl || status < 0 || status > 255) {
        free(data);
        return 0;
    }
    size_t payload_len = length - (size_t)((nl + 1) - data);
    char *payload = (char *)malloc(payload_len + 1);
    if (!payload) {
        free(data);
        return 0;
    }
    memcpy(payload, nl + 1, payload_len);
    payload[payload_len] = '\0';
    free(data);
    *status_out = (int)status;
    *output_out = payload;
    *length_out = payload_len;
    return 1;
}

static void rust_store_failure(const char *path, const char *key, int status,
                               const char *output, size_t length) {
    char header[128];
    int hlen = snprintf(header, sizeof(header), "cfpkg-fail-v1 %s %d\n",
                        key, status);
    if (hlen <= 0 || (size_t)hlen >= sizeof(header)) return;
    size_t total = (size_t)hlen + length;
    char *data = (char *)malloc(total ? total : 1);
    if (!data) return;
    memcpy(data, header, (size_t)hlen);
    if (length && output) memcpy(data + hlen, output, length);
    char error[128];
    if (cfpkg_write_file_atomic(path, data, total, error, sizeof(error)) != 0)
        fprintf(stderr, "cfpkg: warning: cannot write failed object cache: %s\n",
                error);
    free(data);
}

static size_t append_compile_flags(char **argv, size_t argc,
                                   const CfPkgBuildRequest *request,
                                   const CfPkgProfile *profile,
                                   const CfPkgTarget *target,
                                   char **feature_args) {
    const char *backend = target && target->backend ? target->backend : "native";
    if (profile->debug && !request->check_only && !strcmp(backend, "native"))
        argv[argc++] = (char *)"-g";
    /* Rust crates are large single TUs: raised static caps (label table,
     * source buffers) are required in practice; partitioning remains the
     * fallback for the remaining hard limits. */
    argv[argc++] = (char *)"--grow-buffers";
    for (size_t i = 0; i < profile->flag_count; i++)
        argv[argc++] = profile->flags[i];
    if (target) {
        for (size_t i = 0; i < target->flag_count; i++)
            argv[argc++] = target->flags[i];
    }
    (void)feature_args;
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

static int rust_dev_reuse_enabled(void) {
    const char *env = getenv("CFPKG_DEV_REUSE");
    return env && *env && strcmp(env, "0") != 0;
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
    if (!rust_dev_reuse_enabled())
        cache_hash_kv(&ctx, "cfabric_hash", request->cfabric_hash);
    else
        cache_hash_kv(&ctx, "cfabric_hash", "dev-reuse");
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

#define RUST_MAX_PARTS 32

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

typedef struct {
    const CfPkgProfile *profile;
    const CfPkgTarget *target;
    const CfPkgPackageGraph *graph;
    const char *objects_dir;
    char **feature_args;
    int cache_enabled;
    char graph_hash[65];
} RustSplitCtx;

/* Only the graph root crate is compiled with the test harness in a
 * split-object test build; dependencies use their normal objects. */
static int rust_crate_is_test_root(const CfPkgBuildRequest *request,
                                   const RustSplitCtx *ctx,
                                   size_t node_index) {
    return request->test_mode && ctx && ctx->graph &&
           node_index == ctx->graph->root_index;
}

static int rust_job_count(const CfPkgBuildRequest *request) {
    if (request && request->jobs > 0) return request->jobs;
#ifdef _WIN32
    return 1;
#else
    const char *env = getenv("CFPKG_JOBS");
    if (env && *env) {
        long n = strtol(env, NULL, 10);
        if (n >= 1 && n <= 1024) return (int)n;
    }
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus < 1) cpus = 1;
    if (cpus > 64) cpus = 64;
    return (int)cpus;
#endif
}

static int rust_part_paths(const char *objects_dir, const char *crate_name,
                           int parts, int part,
                           char *object_path, size_t object_path_size,
                           char *fingerprint_path, size_t fingerprint_size,
                           char *fail_path, size_t fail_size,
                           char *error, size_t error_size) {
    int w = parts == 1
        ? snprintf(object_path, object_path_size, "%s/%s.o",
                   objects_dir, crate_name)
        : snprintf(object_path, object_path_size, "%s/%s.p%d.o",
                   objects_dir, crate_name, part);
    if (w < 0 || (size_t)w >= object_path_size) {
        snprintf(error, error_size, "object path is too long");
        return -1;
    }
    w = parts == 1
        ? snprintf(fingerprint_path, fingerprint_size, "%s/%s.o.fp",
                   objects_dir, crate_name)
        : snprintf(fingerprint_path, fingerprint_size, "%s/%s.p%d.o.fp",
                   objects_dir, crate_name, part);
    if (w < 0 || (size_t)w >= fingerprint_size) {
        snprintf(error, error_size, "object path is too long");
        return -1;
    }
    w = parts == 1
        ? snprintf(fail_path, fail_size, "%s/%s.o.fail",
                   objects_dir, crate_name)
        : snprintf(fail_path, fail_size, "%s/%s.p%d.o.fail",
                   objects_dir, crate_name, part);
    if (w < 0 || (size_t)w >= fail_size) {
        snprintf(error, error_size, "object path is too long");
        return -1;
    }
    return 0;
}


static void rust_append_env_dep(const char *src, const char *dst);

#ifndef _WIN32
typedef struct {
    int active;
    int spawned;
    int have_key;
    pid_t pid;
    char part_arg[48];
    char object_path[CFPKG_PATH_MAX];
    char fingerprint_path[CFPKG_PATH_MAX];
    char fail_path[CFPKG_PATH_MAX];
    char cache_key[65];
    char result_path[CFPKG_PATH_MAX];
    char dep_path[CFPKG_PATH_MAX];
} RustPartJob;
#endif

/* Compile all uncached parts of a crate concurrently. The normal sequential
 * loop below then either reuses these cached objects/failures or compiles any
 * remaining parts (for example if a key was unavailable). */
static void rust_precompile_parts_parallel(const CfPkgBuildRequest *request,
                                           const RustSplitCtx *ctx,
                                           size_t node_index,
                                           const char *graph_path,
                                           int parts) {
#ifndef _WIN32
    if (parts <= 1 || !ctx->cache_enabled || !request->node_hashes ||
        !request->cfabric_hash)
        return;
    const CfPkgPackageNode *node = &ctx->graph->nodes[node_index];
    RustPartJob *jobs = (RustPartJob *)calloc((size_t)parts, sizeof(*jobs));
    if (!jobs) return;
    int pending = 0;
    for (int part = 0; part < parts; part++) {
        RustPartJob *job = &jobs[part];
        char path_error[128];
        if (rust_part_paths(ctx->objects_dir, node->crate_name, parts, part,
                            job->object_path, sizeof(job->object_path),
                            job->fingerprint_path, sizeof(job->fingerprint_path),
                            job->fail_path, sizeof(job->fail_path),
                            path_error, sizeof(path_error)) != 0)
            goto done;
        if (compute_object_cache_key(request, node_index, part, parts,
                                     ctx->graph_hash, job->cache_key) != 0)
            goto done;
        job->have_key = 1;
        if (cfpkg_is_regular_file(job->object_path) &&
            fingerprint_matches(job->fingerprint_path, job->cache_key)) {
            char meta_error[256];
            meta_error[0] = '\0';
            if (validate_crate_metadata(job->object_path, node->crate_name,
                                        meta_error, sizeof(meta_error)) == 0)
                continue;
        }
        int cached_status = 0;
        char *cached_out = NULL;
        size_t cached_len = 0;
        if (rust_load_failure(job->fail_path, job->cache_key, &cached_status,
                              &cached_out, &cached_len)) {
            free(cached_out);
            goto done;
        }
        if (snprintf(job->result_path, sizeof(job->result_path), "%s.pres",
                     job->object_path) >= (int)sizeof(job->result_path) ||
            snprintf(job->dep_path, sizeof(job->dep_path), "%s.pdep",
                     job->object_path) >= (int)sizeof(job->dep_path))
            goto done;
        job->active = 1;
        pending++;
    }
    if (!pending) goto done;
    for (int part = 0; part < parts; part++) {
        RustPartJob *job = &jobs[part];
        if (!job->active) continue;
        remove(job->result_path);
        remove(job->dep_path);
        pid_t pid = fork();
        if (pid < 0) continue;
        if (pid == 0) {
            size_t argv_cap = 64 + ctx->profile->flag_count +
                              (ctx->target ? ctx->target->flag_count : 0) +
                              request->feature_count * 2 +
                              request->extra_cfg_count * 2;
            char **cargv = (char **)calloc(argv_cap, sizeof(*cargv));
            if (!cargv) _exit(1);
            size_t argc = 0;
            cargv[argc++] = (char *)request->cfabric_path;
            argc = append_compile_flags(cargv, argc, request, ctx->profile,
                                        ctx->target, ctx->feature_args);
            cargv[argc++] = (char *)"--crate-graph";
            cargv[argc++] = (char *)graph_path;
            if (rust_crate_is_test_root(request, ctx, node_index))
                cargv[argc++] = (char *)"--rust-test";
            snprintf(job->part_arg, sizeof(job->part_arg), "--rust-part=%d/%d",
                     part, parts);
            cargv[argc++] = job->part_arg;
            cargv[argc++] = (char *)"-c";
            cargv[argc++] = (char *)"-o";
            cargv[argc++] = job->object_path;
            cargv[argc++] = (char *)node->source_path;
            cargv[argc] = NULL;
            CfPkgBuildRequest child_req = *request;
            if (child_req.rust_env_depfile && child_req.rust_env_depfile[0])
                child_req.rust_env_depfile = job->dep_path;
            char *captured = NULL;
            size_t captured_len = 0;
            int status = run_with_request_env_capture(
                cargv, &child_req, &captured, &captured_len);
            FILE *rf = fopen(job->result_path, "wb");
            if (!rf) status = 127;
            if (rf) {
                fprintf(rf, "%d %zu\n", status, captured_len);
                if (captured_len && captured)
                    fwrite(captured, 1, captured_len, rf);
                if (fclose(rf) != 0 && status == 0) status = 1;
            }
            free(captured);
            _exit(status == 0 ? 0 : 1);
        }
        job->pid = pid;
        job->spawned = 1;
    }
    for (int part = 0; part < parts; part++) {
        RustPartJob *job = &jobs[part];
        if (!job->active || !job->spawned) continue;
        int wstatus = 0;
        (void)waitpid(job->pid, &wstatus, 0);
        char *result = NULL;
        size_t result_len = 0;
        char read_error[128];
        int status = 1;
        char *captured = NULL;
        size_t captured_len = 0;
        if (cfpkg_read_file(job->result_path, &result, &result_len,
                            read_error, sizeof(read_error)) == 0) {
            char *nl = result ? (char *)memchr(result, '\n', result_len) : NULL;
            if (nl) {
                long parsed_status = 1;
                unsigned long parsed_len = 0;
                if (sscanf(result, "%ld %lu", &parsed_status, &parsed_len) == 2) {
                    status = (int)parsed_status;
                    size_t payload = result_len - (size_t)((nl + 1) - result);
                    captured = nl + 1;
                    captured_len = (size_t)parsed_len <= payload
                                       ? (size_t)parsed_len : payload;
                }
            }
        }
        if (request->rust_env_depfile && request->rust_env_depfile[0])
            rust_append_env_dep(job->dep_path, request->rust_env_depfile);
        remove(job->dep_path);
        remove(job->result_path);
        char meta_error[256];
        meta_error[0] = '\0';
        if (status == 0) {
            if (!cfpkg_is_regular_file(job->object_path)) {
                snprintf(meta_error, sizeof(meta_error),
                         "cfpkg: error: cfabric reported success but did not produce '%s'\n",
                         job->object_path);
                captured = meta_error;
                captured_len = strlen(meta_error);
                status = 1;
            } else if (validate_crate_metadata(job->object_path,
                                               node->crate_name,
                                               meta_error,
                                               sizeof(meta_error)) != 0) {
                size_t mlen = strlen(meta_error);
                memmove(meta_error + 14, meta_error,
                        mlen < sizeof(meta_error) - 15
                            ? mlen + 1 : sizeof(meta_error) - 15);
                memcpy(meta_error, "cfpkg: error: ", 14);
                captured = meta_error;
                captured_len = strlen(meta_error);
                status = 1;
            }
        }
        if (status == 0) {
            remove(job->fail_path);
            char fp_text[66];
            snprintf(fp_text, sizeof(fp_text), "%s\n", job->cache_key);
            char fp_error[256];
            fp_error[0] = '\0';
            if (cfpkg_write_file_atomic(job->fingerprint_path, fp_text,
                                        strlen(fp_text), fp_error,
                                        sizeof(fp_error)) != 0)
                fprintf(stderr,
                        "cfpkg: warning: cannot write object cache: %s\n",
                        fp_error);
        } else if (job->have_key) {
            rust_store_failure(job->fail_path, job->cache_key,
                               status > 0 ? status : 1,
                               captured, captured_len);
        }
        free(result);
    }
done:
    free(jobs);
#else
    (void)request;
    (void)ctx;
    (void)node_index;
    (void)graph_path;
    (void)parts;
#endif
}

#ifndef _WIN32
/* Parse/mono/check a crate once and emit every partition object from that
 * single checked state via cfabric's --rust-part-out batch mode. The normal
 * per-part cache files are populated here so the sequential loop below only
 * validates them. */
static void rust_precompile_crate_batch(const CfPkgBuildRequest *request,
                                        const RustSplitCtx *ctx,
                                        size_t node_index,
                                        const char *graph_path,
                                        int parts) {
    if (parts <= 1 || !ctx->cache_enabled || !request->node_hashes ||
        !request->cfabric_hash)
        return;
    const char *batch_env = getenv("CFPKG_RUST_BATCH");
    if (batch_env && !strcmp(batch_env, "0")) return;
    const CfPkgPackageNode *node = &ctx->graph->nodes[node_index];
    char **obj_paths = (char **)calloc((size_t)parts, sizeof(*obj_paths));
    char **fp_paths = (char **)calloc((size_t)parts, sizeof(*fp_paths));
    char **fail_paths = (char **)calloc((size_t)parts, sizeof(*fail_paths));
    char (*keys)[65] = (char (*)[65])calloc((size_t)parts, sizeof(*keys));
    unsigned char *active = (unsigned char *)calloc((size_t)parts, 1);
    if (!obj_paths || !fp_paths || !fail_paths || !keys || !active) {
        free(obj_paths); free(fp_paths); free(fail_paths); free(keys); free(active);
        return;
    }
    int any_active = 0;
    int bail = 0;
    for (int part = 0; part < parts; part++) {
        char op[CFPKG_PATH_MAX], fp[CFPKG_PATH_MAX], fl[CFPKG_PATH_MAX];
        char path_error[128];
        if (rust_part_paths(ctx->objects_dir, node->crate_name, parts, part,
                            op, sizeof(op), fp, sizeof(fp), fl, sizeof(fl),
                            path_error, sizeof(path_error)) != 0 ||
            compute_object_cache_key(request, node_index, part, parts,
                                     ctx->graph_hash, keys[part]) != 0) {
            bail = 1;
            break;
        }
        obj_paths[part] = dup_cstr(op);
        fp_paths[part] = dup_cstr(fp);
        fail_paths[part] = dup_cstr(fl);
        if (!obj_paths[part] || !fp_paths[part] || !fail_paths[part]) {
            bail = 1;
            break;
        }
        if (cfpkg_is_regular_file(op) && fingerprint_matches(fp, keys[part])) {
            char meta_error[256];
            meta_error[0] = '\0';
            if (validate_crate_metadata(op, node->crate_name, meta_error,
                                        sizeof(meta_error)) == 0)
                continue;
        }
        int cached_status = 0;
        char *cached_out = NULL;
        size_t cached_len = 0;
        if (rust_load_failure(fl, keys[part], &cached_status, &cached_out,
                              &cached_len)) {
            free(cached_out);
            bail = 1;
            break;
        }
        active[part] = 1;
        any_active = 1;
    }
    if (bail || !any_active) goto done;
    {
        size_t argv_cap = 80 + ctx->profile->flag_count +
                          (ctx->target ? ctx->target->flag_count : 0) +
                          request->feature_count * 2 +
                          request->extra_cfg_count * 2 +
                          (size_t)parts * 2;
        char **argv = (char **)calloc(argv_cap, sizeof(*argv));
        if (!argv) goto done;
        size_t argc = 0;
        argv[argc++] = (char *)request->cfabric_path;
        argc = append_compile_flags(argv, argc, request, ctx->profile,
                                    ctx->target, ctx->feature_args);
        argv[argc++] = (char *)"--crate-graph";
        argv[argc++] = (char *)graph_path;
        if (rust_crate_is_test_root(request, ctx, node_index))
            argv[argc++] = (char *)"--rust-test";
        argv[argc++] = (char *)"-c";
        argv[argc++] = (char *)"-o";
        argv[argc++] = obj_paths[0];
        for (int part = 0; part < parts; part++) {
            argv[argc++] = (char *)"--rust-part-out";
            argv[argc++] = obj_paths[part];
        }
        argv[argc++] = (char *)node->source_path;
        argv[argc] = NULL;
        char dep_tmp[CFPKG_PATH_MAX];
        dep_tmp[0] = '\0';
        CfPkgBuildRequest child_req = *request;
        if (request->rust_env_depfile && request->rust_env_depfile[0]) {
            snprintf(dep_tmp, sizeof(dep_tmp), "%s/.batchdep.%ld.%zu",
                     ctx->objects_dir, (long)getpid(), node_index);
            remove(dep_tmp);
            child_req.rust_env_depfile = dep_tmp;
        }
        char *captured = NULL;
        size_t captured_len = 0;
        int status = run_with_request_env_capture(argv, &child_req,
                                                  &captured, &captured_len);
        if (status == 0) {
            for (int part = 0; part < parts; part++) {
                if (!active[part]) continue;
                char meta_error[256];
                meta_error[0] = '\0';
                if (!cfpkg_is_regular_file(obj_paths[part]) ||
                    validate_crate_metadata(obj_paths[part], node->crate_name,
                                            meta_error, sizeof(meta_error)) != 0) {
                    const char *msg = cfpkg_is_regular_file(obj_paths[part])
                        ? meta_error : "cfabric reported success but did not produce object";
                    free(captured);
                    captured = (char *)malloc(strlen(msg) + 1);
                    if (captured) memcpy(captured, msg, strlen(msg) + 1);
                    captured_len = captured ? strlen(captured) : 0;
                    status = 1;
                    break;
                }
            }
        }
        if (status == 0) {
            for (int part = 0; part < parts; part++) {
                if (!active[part]) continue;
                remove(fail_paths[part]);
                char fp_text[66];
                snprintf(fp_text, sizeof(fp_text), "%s\n", keys[part]);
                char fp_error[256];
                fp_error[0] = '\0';
                if (cfpkg_write_file_atomic(fp_paths[part], fp_text,
                                            strlen(fp_text), fp_error,
                                            sizeof(fp_error)) != 0)
                    fprintf(stderr,
                            "cfpkg: warning: cannot write object cache: %s\n",
                            fp_error);
            }
            if (dep_tmp[0] && request->rust_env_depfile &&
                request->rust_env_depfile[0])
                rust_append_env_dep(dep_tmp, request->rust_env_depfile);
        } else {
            for (int part = 0; part < parts; part++) {
                if (!active[part]) continue;
                rust_store_failure(fail_paths[part], keys[part],
                                   status > 0 ? status : 1,
                                   captured, captured_len);
            }
        }
        if (dep_tmp[0]) remove(dep_tmp);
        free(captured);
        free(argv);
    }
done:
    for (int part = 0; part < parts; part++) {
        free(obj_paths[part]);
        free(fp_paths[part]);
        free(fail_paths[part]);
    }
    free(obj_paths); free(fp_paths); free(fail_paths); free(keys); free(active);
}
#endif

/* Compile all parts of one crate in the current process, handing retries and
 * per-part cache entries. Returns 0 and sets *out_parts on success. */
#ifndef _WIN32
/* Parallel per-partition compile when object caching is disabled. Returns
 * cfabric's status and captured diagnostics; all objects are emitted from one
 * parse/check via --rust-part-out. */
static int rust_compile_crate_batch_nocache(const CfPkgBuildRequest *request,
                                            const RustSplitCtx *ctx,
                                            size_t node_index,
                                            const char *graph_path,
                                            int parts,
                                            char **out_captured,
                                            size_t *out_captured_len) {
    const CfPkgPackageNode *node = &ctx->graph->nodes[node_index];
    char **paths = (char **)calloc((size_t)parts, sizeof(*paths));
    if (!paths) return 1;
    int status = 1;
    char **argv = NULL;
    char *captured = NULL;
    size_t captured_len = 0;
    char dep_tmp[CFPKG_PATH_MAX];
    dep_tmp[0] = '\0';
    for (int part = 0; part < parts; part++) {
        char op[CFPKG_PATH_MAX], fp[CFPKG_PATH_MAX], fl[CFPKG_PATH_MAX];
        char path_error[128];
        if (rust_part_paths(ctx->objects_dir, node->crate_name, parts, part,
                            op, sizeof(op), fp, sizeof(fp), fl, sizeof(fl),
                            path_error, sizeof(path_error)) != 0)
            goto done;
        paths[part] = dup_cstr(op);
        if (!paths[part]) goto done;
    }
    size_t argv_cap = 80 + ctx->profile->flag_count +
                      (ctx->target ? ctx->target->flag_count : 0) +
                      request->feature_count * 2 +
                      request->extra_cfg_count * 2 +
                      (size_t)parts * 2;
    argv = (char **)calloc(argv_cap, sizeof(*argv));
    if (!argv) goto done;
    size_t argc = 0;
    argv[argc++] = (char *)request->cfabric_path;
    argc = append_compile_flags(argv, argc, request, ctx->profile,
                                ctx->target, ctx->feature_args);
    argv[argc++] = (char *)"--crate-graph";
    argv[argc++] = (char *)graph_path;
    if (rust_crate_is_test_root(request, ctx, node_index))
        argv[argc++] = (char *)"--rust-test";
    argv[argc++] = (char *)"-c";
    argv[argc++] = (char *)"-o";
    argv[argc++] = paths[0];
    for (int part = 0; part < parts; part++) {
        argv[argc++] = (char *)"--rust-part-out";
        argv[argc++] = paths[part];
    }
    argv[argc++] = (char *)node->source_path;
    argv[argc] = NULL;
    CfPkgBuildRequest child_req = *request;
    if (request->rust_env_depfile && request->rust_env_depfile[0]) {
        snprintf(dep_tmp, sizeof(dep_tmp), "%s/.batchdep.%ld.%zu",
                 ctx->objects_dir, (long)getpid(), node_index);
        remove(dep_tmp);
        child_req.rust_env_depfile = dep_tmp;
    }
    status = run_with_request_env_capture(argv, &child_req, &captured,
                                          &captured_len);
    if (status == 0) {
        for (int part = 0; part < parts; part++) {
            char meta_error[256];
            meta_error[0] = '\0';
            if (!cfpkg_is_regular_file(paths[part]) ||
                validate_crate_metadata(paths[part], node->crate_name,
                                        meta_error, sizeof(meta_error)) != 0) {
                const char *msg = cfpkg_is_regular_file(paths[part])
                    ? meta_error : "cfabric reported success but did not produce object";
                free(captured);
                captured = (char *)malloc(strlen(msg) + 1);
                if (captured) memcpy(captured, msg, strlen(msg) + 1);
                captured_len = captured ? strlen(captured) : 0;
                status = 1;
                break;
            }
        }
    }
    if (status == 0 && dep_tmp[0] && request->rust_env_depfile &&
        request->rust_env_depfile[0])
        rust_append_env_dep(dep_tmp, request->rust_env_depfile);
    if (status == 0) {
        char hint_path[CFPKG_PATH_MAX];
        int hn = snprintf(hint_path, sizeof(hint_path), "%s/%s.parts",
                          ctx->objects_dir, node->crate_name);
        if (hn > 0 && (size_t)hn < sizeof(hint_path)) {
            char hint_text[32];
            int htn = snprintf(hint_text, sizeof(hint_text), "%d\n", parts);
            char herr[128];
            (void)cfpkg_write_file_atomic(hint_path, hint_text,
                                          (size_t)(htn > 0 ? htn : 0),
                                          herr, sizeof(herr));
        }
    }
    if (out_captured) *out_captured = captured;
    else free(captured);
    if (out_captured_len) *out_captured_len = captured_len;
    captured = NULL;
done:
    if (dep_tmp[0]) remove(dep_tmp);
    if (captured) free(captured);
    free(argv);
    for (int part = 0; part < parts; part++) free(paths[part]);
    free(paths);
    return status;
}
#endif

static int rust_build_crate_parts(const CfPkgBuildRequest *request,
                                  const RustSplitCtx *ctx,
                                  size_t node_index,
                                  const char *graph_path,
                                  int *out_parts) {
    const CfPkgPackageGraph *graph = ctx->graph;
    const CfPkgPackageNode *node = &graph->nodes[node_index];
    const CfPkgProfile *profile = ctx->profile;
    const CfPkgTarget *target = ctx->target;
    size_t argv_cap = 48 + profile->flag_count +
                      (target ? target->flag_count : 0) +
                      request->feature_count * 2 +
                      request->extra_cfg_count * 2;
    char **argv = (char **)calloc(argv_cap, sizeof(*argv));
    if (!argv) return 1;
    int parts = rust_part_count();
    char parts_hint_path[CFPKG_PATH_MAX];
    parts_hint_path[0] = '\0';
    if (!getenv("CFPKG_RUST_PARTS")) {
        int w = snprintf(parts_hint_path, sizeof(parts_hint_path),
                         "%s/%s.parts", ctx->objects_dir, node->crate_name);
        if (w > 0 && (size_t)w < sizeof(parts_hint_path)) {
            FILE *hf = fopen(parts_hint_path, "r");
            int hint = 0;
            if (hf) {
                if (fscanf(hf, "%d", &hint) == 1 && hint >= 1 &&
                    hint <= RUST_MAX_PARTS) {
                    int p = 1;
                    while (p < hint) p *= 2;
                    parts = p <= RUST_MAX_PARTS ? p : RUST_MAX_PARTS;
                }
                fclose(hf);
            }
        }
    }
    for (;;) {
#ifndef _WIN32
        if (!ctx->cache_enabled && parts > 1) {
            const char *batch_env = getenv("CFPKG_RUST_BATCH");
            if (!batch_env || strcmp(batch_env, "0") != 0) {
                char *bcaptured = NULL;
                size_t bcaptured_len = 0;
                int bstatus = rust_compile_crate_batch_nocache(
                    request, ctx, node_index, graph_path, parts,
                    &bcaptured, &bcaptured_len);
                if (bstatus == 0) {
                    free(bcaptured);
                    *out_parts = parts;
                    free(argv);
                    return 0;
                }
                if (bcaptured && bcaptured_len)
                    fwrite(bcaptured, 1, bcaptured_len, stderr);
                int retryable = rust_failure_is_split_retryable(
                    bcaptured ? bcaptured : "", bcaptured_len);
                free(bcaptured);
                if (!retryable || parts >= RUST_MAX_PARTS) {
                    free(argv);
                    return 1;
                }
                fprintf(stderr,
                        "cfpkg: note: retrying crate '%s' in %d objects\n",
                        node->crate_name, parts * 2);
                parts *= 2;
                continue;
            }
        }
        rust_precompile_crate_batch(request, ctx, node_index, graph_path, parts);
#endif
        rust_precompile_parts_parallel(request, ctx, node_index, graph_path, parts);
        int all_ok = 1;
        int retryable_failure = 0;
        for (int part = 0; part < parts; part++) {
            char object_path[CFPKG_PATH_MAX];
            char fingerprint_path[CFPKG_PATH_MAX];
            char fail_path[CFPKG_PATH_MAX];
            char path_error[128];
            if (rust_part_paths(ctx->objects_dir, node->crate_name, parts,
                                part, object_path, sizeof(object_path),
                                fingerprint_path, sizeof(fingerprint_path),
                                fail_path, sizeof(fail_path), path_error,
                                sizeof(path_error)) != 0) {
                fprintf(stderr, "cfpkg: error: %s\n", path_error);
                all_ok = 0;
                retryable_failure = 0;
                break;
            }
            char cache_key[65];
            cache_key[0] = '\0';
            char calc_error[128];
            int have_key = ctx->cache_enabled &&
                compute_object_cache_key(request, node_index, part, parts,
                                         ctx->graph_hash, cache_key) == 0;
            if (have_key && cfpkg_is_regular_file(object_path) &&
                fingerprint_matches(fingerprint_path, cache_key)) {
                char meta_error[256];
                meta_error[0] = '\0';
                if (validate_crate_metadata(object_path, node->crate_name,
                                            meta_error, sizeof(meta_error)) == 0)
                    continue;
            }
            int status = 0;
            char *captured = NULL;
            size_t captured_len = 0;
            int cached_failure = 0;
            if (have_key && rust_load_failure(fail_path, cache_key, &status,
                                               &captured, &captured_len)) {
                cached_failure = 1;
                fprintf(stderr,
                        "cfpkg: note: reusing cached failure for '%s' "
                        "(use --no-cache to recompile)\n",
                        node->crate_name);
                if (captured_len)
                    fwrite(captured, 1, captured_len, stderr);
                fflush(stderr);
            } else {
                if (have_key) {
                    remove(fingerprint_path);
                    remove(fail_path);
                }
                size_t argc = 0;
                argv[argc++] = (char *)request->cfabric_path;
                argc = append_compile_flags(argv, argc, request, profile, target,
                                            ctx->feature_args);
                argv[argc++] = (char *)"--crate-graph";
                argv[argc++] = (char *)graph_path;
                if (rust_crate_is_test_root(request, ctx, node_index))
                    argv[argc++] = (char *)"--rust-test";
                char part_arg[48];
                if (parts > 1) {
                    snprintf(part_arg, sizeof(part_arg), "--rust-part=%d/%d",
                             part, parts);
                    argv[argc++] = part_arg;
                }
                argv[argc++] = (char *)"-c";
                argv[argc++] = (char *)"-o";
                argv[argc++] = (char *)object_path;
                argv[argc++] = (char *)node->source_path;
                argv[argc] = NULL;
                status = run_with_request_env_capture(argv, request,
                                                      &captured,
                                                      &captured_len);
            }
            if (status != 0) {
                if (!cached_failure && have_key && status > 0)
                    rust_store_failure(fail_path, cache_key, status,
                                       captured, captured_len);
                retryable_failure = rust_failure_is_split_retryable(
                    captured ? captured : "", captured_len);
                free(captured);
                all_ok = 0;
                break;
            }
            free(captured);
            if (!cfpkg_is_regular_file(object_path)) {
                fprintf(stderr,
                        "cfpkg: error: cfabric reported success but did not produce '%s'\n",
                        object_path);
                retryable_failure = 0;
                all_ok = 0;
                break;
            }
            char meta_error[256];
            meta_error[0] = '\0';
            if (validate_crate_metadata(object_path, node->crate_name,
                                        meta_error, sizeof(meta_error)) != 0) {
                fprintf(stderr, "cfpkg: error: %s\n",
                        meta_error[0] ? meta_error : "invalid crate metadata");
                retryable_failure = 0;
                all_ok = 0;
                break;
            }
            if (have_key) {
                remove(fail_path);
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
            (void)calc_error;
        }
        if (all_ok) {
            if (parts_hint_path[0]) {
                char hint_text[32];
                int hn = snprintf(hint_text, sizeof(hint_text), "%d\n", parts);
                char herr[128];
                (void)cfpkg_write_file_atomic(parts_hint_path, hint_text,
                                              (size_t)(hn > 0 ? hn : 0),
                                              herr, sizeof(herr));
            }
            *out_parts = parts;
            free(argv);
            return 0;
        }
        if (!retryable_failure || parts >= RUST_MAX_PARTS) {
            free(argv);
            return 1;
        }
        fprintf(stderr,
                "cfpkg: note: retrying crate '%s' in %d objects\n",
                node->crate_name, parts * 2);
        parts *= 2;
    }
}

static void rust_append_env_dep(const char *src, const char *dst) {
    if (!src || !*src || !dst || !*dst) return;
    char *data = NULL;
    size_t length = 0;
    char error[128];
    if (cfpkg_read_file(src, &data, &length, error, sizeof(error)) != 0 || !length)
        return;
    FILE *out = fopen(dst, "ab");
    if (out) {
        fwrite(data, 1, length, out);
        fclose(out);
    }
    free(data);
}

#ifndef _WIN32
/* Compile all uncached single-part crates in one cfabric invocation:
 * parse, mono, check, borrow-check, and fold the crate graph ONCE, then
 * fork parallel workers for per-crate lowering + native codegen.
 * Marks successfully produced crates in done_mask[i] = 1 and populates
 * object_counts[i] / object_paths[i * RUST_MAX_PARTS]. Any crate that
 * fails (e.g. needing partition retry) stays 0 and falls back cleanly. */
static int rust_try_single_pass_crates(const CfPkgBuildRequest *request,
                                       const RustSplitCtx *ctx,
                                       int job_count,
                                       unsigned char *done_mask,
                                       char **object_paths,
                                       size_t *object_counts) {
    const CfPkgPackageGraph *graph = ctx->graph;
    if (!graph || graph->node_count < 2 || graph->node_count > 256) return 0;
    if (getenv("CFPKG_RUST_PARTS")) return 0;
    const char *sp_env = getenv("CFPKG_RUST_SINGLE_PASS");
    if (sp_env && !strcmp(sp_env, "0")) return 0;
    /* On many-core hosts (>4 jobs) or tiny graphs (<4 crates), parallel
     * per-crate builds beat single-pass fork-after-parse wall time; on
     * low-core hosts (<=4 jobs) with >=4 crates, or when explicitly opted in,
     * single-pass wins by parsing the crate graph only once. */
    if ((!sp_env || !*sp_env) && (job_count > 4 || graph->node_count < 4))
        return 0;
    if (graph->root_index >= graph->node_count) return 0;

    int hard_fail = 0;
    size_t n = graph->node_count;
    char **obj_paths = (char **)calloc(n, sizeof(*obj_paths));
    char **fp_paths = (char **)calloc(n, sizeof(*fp_paths));
    char **fail_paths = (char **)calloc(n, sizeof(*fail_paths));
    char **crate_args = (char **)calloc(n, sizeof(*crate_args));
    char (*keys)[65] = (char (*)[65])calloc(n, sizeof(*keys));
    unsigned char *pending = (unsigned char *)calloc(n, 1);
    if (!obj_paths || !fp_paths || !fail_paths || !crate_args || !keys || !pending)
        goto cleanup;

    size_t pending_count = 0;
    for (size_t i = 0; i < n; i++) {
        const CfPkgPackageNode *node = &graph->nodes[i];
        char op[CFPKG_PATH_MAX], fp[CFPKG_PATH_MAX], fl[CFPKG_PATH_MAX];
        char perr[128];
        if (rust_part_paths(ctx->objects_dir, node->crate_name, 1, 0,
                            op, sizeof(op), fp, sizeof(fp), fl, sizeof(fl),
                            perr, sizeof(perr)) != 0)
            continue;
        /* Respect existing multi-part hint if present. */
        char hint_path[CFPKG_PATH_MAX];
        if (snprintf(hint_path, sizeof(hint_path), "%s/%s.parts",
                     ctx->objects_dir, node->crate_name) < (int)sizeof(hint_path)) {
            FILE *hf = fopen(hint_path, "r");
            int hint = 0;
            if (hf) {
                if (fscanf(hf, "%d", &hint) == 1 && hint > 1) {
                    fclose(hf);
                    continue;
                }
                fclose(hf);
            }
        }
        int have_key = ctx->cache_enabled &&
            compute_object_cache_key(request, i, 0, 1, ctx->graph_hash, keys[i]) == 0;
        if (have_key && cfpkg_is_regular_file(op) &&
            fingerprint_matches(fp, keys[i])) {
            char merr[256];
            merr[0] = '\0';
            if (validate_crate_metadata(op, node->crate_name, merr, sizeof(merr)) == 0) {
                object_counts[i] = 1;
                object_paths[i * RUST_MAX_PARTS] = dup_cstr(op);
                if (object_paths[i * RUST_MAX_PARTS]) done_mask[i] = 1;
                continue;
            }
        }
        obj_paths[i] = dup_cstr(op);
        fp_paths[i] = dup_cstr(fp);
        fail_paths[i] = dup_cstr(fl);
        size_t alen = strlen(node->crate_name) + 1 + strlen(op) + 1;
        crate_args[i] = (char *)malloc(alen);
        if (!obj_paths[i] || !fp_paths[i] || !fail_paths[i] || !crate_args[i])
            goto cleanup;
        snprintf(crate_args[i], alen, "%s=%s", node->crate_name, op);
        pending[i] = 1;
        pending_count++;
    }
    if (pending_count < 2) goto cleanup;

    char whole_graph[CFPKG_PATH_MAX];
    char gerr[256];
    if ((size_t)snprintf(whole_graph, sizeof(whole_graph), "%s/.whole.graph",
                         ctx->objects_dir) >= sizeof(whole_graph))
        goto cleanup;
    if (cfpkg_rust_write_crate_graph(graph, request, NULL, whole_graph, gerr, sizeof(gerr)) != 0)
        goto cleanup;

    size_t argv_cap = 80 + ctx->profile->flag_count +
                      (ctx->target ? ctx->target->flag_count : 0) +
                      request->feature_count * 2 +
                      request->extra_cfg_count * 2 +
                      pending_count * 2;
    char **argv = (char **)calloc(argv_cap, sizeof(*argv));
    if (!argv) goto cleanup;
    size_t argc = 0;
    argv[argc++] = (char *)request->cfabric_path;
    argc = append_compile_flags(argv, argc, request, ctx->profile,
                                ctx->target, ctx->feature_args);
    argv[argc++] = (char *)"--crate-graph";
    argv[argc++] = whole_graph;
    char jobs_arg[32];
    snprintf(jobs_arg, sizeof(jobs_arg), "--rust-jobs=%d", job_count > 0 ? job_count : 1);
    argv[argc++] = jobs_arg;
    if (request->test_mode)
        argv[argc++] = (char *)"--rust-test";
    const char *first_obj = NULL;
    for (size_t i = 0; i < n; i++) {
        if (!pending[i]) continue;
        if (!first_obj) first_obj = obj_paths[i];
        remove(obj_paths[i]);
        argv[argc++] = (char *)"--rust-crate-out";
        argv[argc++] = crate_args[i];
    }
    argv[argc++] = (char *)"-c";
    argv[argc++] = (char *)"-o";
    argv[argc++] = (char *)first_obj;
    argv[argc++] = (char *)graph->nodes[graph->root_index].source_path;
    argv[argc] = NULL;

    char *captured = NULL;
    size_t captured_len = 0;
    int status = run_with_request_env_capture(argv, request, &captured, &captured_len);
    free(argv);
    if (status == 0) {
        for (size_t i = 0; i < n; i++) {
            if (!pending[i]) continue;
            const CfPkgPackageNode *node = &graph->nodes[i];
            char merr[256];
            merr[0] = '\0';
            if (cfpkg_is_regular_file(obj_paths[i]) &&
                validate_crate_metadata(obj_paths[i], node->crate_name,
                                        merr, sizeof(merr)) == 0) {
                object_counts[i] = 1;
                object_paths[i * RUST_MAX_PARTS] = dup_cstr(obj_paths[i]);
                if (object_paths[i * RUST_MAX_PARTS]) {
                    done_mask[i] = 1;
                    if (ctx->cache_enabled && keys[i][0]) {
                        remove(fail_paths[i]);
                        char fp_text[66];
                        snprintf(fp_text, sizeof(fp_text), "%s\n", keys[i]);
                        char ferr[128];
                        (void)cfpkg_write_file_atomic(fp_paths[i], fp_text,
                                                      strlen(fp_text), ferr,
                                                      sizeof(ferr));
                    }
                }
            }
        }
    } else if (!rust_failure_is_split_retryable(captured ? captured : "",
                                                captured_len)) {
        if (captured && captured_len)
            fwrite(captured, 1, captured_len, stderr);
        fflush(stderr);
        hard_fail = 1;
    }
    free(captured);

cleanup:
    if (obj_paths) { for (size_t i = 0; i < n; i++) free(obj_paths[i]); free(obj_paths); }
    if (fp_paths) { for (size_t i = 0; i < n; i++) free(fp_paths[i]); free(fp_paths); }
    if (fail_paths) { for (size_t i = 0; i < n; i++) free(fail_paths[i]); free(fail_paths); }
    if (crate_args) { for (size_t i = 0; i < n; i++) free(crate_args[i]); free(crate_args); }
    free(keys);
    free(pending);
    return hard_fail;
}
#endif

/* Compile each crate into its own object with every other crate treated as
 * external. Independent ready crates compile in parallel worker processes
 * (up to -j/--jobs or CFPKG_JOBS), while each crate still retries its own
 * parts and records success/failure cache entries independently. */
static int rust_build_split_objects(const CfPkgBuildRequest *request,
                                    char **feature_args, char *error,
                                    size_t error_size) {
    const CfPkgProfile *profile = request->profile;
    const CfPkgPackageGraph *graph = request->graph;
    const CfPkgTarget *target = request->target;
    const char *base = request->target_dir ? request->target_dir : "target";
    const char *target_name = target && target->name ? target->name : "host";
    char objects_dir[CFPKG_PATH_MAX];
    /* Test builds keep their own objects: the root crate object carries
     * the harness and must never satisfy a normal build fingerprint. */
    if ((size_t)snprintf(objects_dir, sizeof(objects_dir),
                         "%s/cfg/objects/%s/%s%s", base, target_name,
                         profile->name,
                         request->test_mode ? "-test" : "") >= sizeof(objects_dir)) {
        snprintf(error, error_size, "target directory path is too long");
        return 1;
    }
    if (cfpkg_mkdir_p(objects_dir, error, error_size) != 0) return 1;

    size_t link_capacity = 8 + graph->node_count * RUST_MAX_PARTS;
    char **link_argv = (char **)calloc(link_capacity, sizeof(*link_argv));
    char **object_paths = (char **)calloc(
        graph->node_count ? graph->node_count * RUST_MAX_PARTS : 1,
        sizeof(*object_paths));
    size_t *object_counts =
        (size_t *)calloc(graph->node_count ? graph->node_count : 1,
                         sizeof(*object_counts));
    if (!link_argv || !object_paths || !object_counts) {
        free(link_argv);
        free(object_paths);
        free(object_counts);
        snprintf(error, error_size, "out of memory");
        return 1;
    }
    RustSplitCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.profile = profile;
    ctx.target = target;
    ctx.graph = graph;
    ctx.objects_dir = objects_dir;
    ctx.feature_args = feature_args;
    ctx.cache_enabled = !rust_cache_disabled() && request->node_hashes &&
                        request->cfabric_hash;
    if (ctx.cache_enabled) compute_graph_hash(graph, ctx.graph_hash);

    int result = 0;
    int job_count = rust_job_count(request);
    if (job_count < 1) job_count = 1;
    if ((size_t)job_count > graph->node_count)
        job_count = graph->node_count ? (int)graph->node_count : 1;
    unsigned char *done_mask = (unsigned char *)calloc(
        graph->node_count ? graph->node_count : 1, 1);
    if (!done_mask) {
        free(link_argv);
        free(object_paths);
        free(object_counts);
        snprintf(error, error_size, "out of memory");
        return 1;
    }
#ifndef _WIN32
    if (rust_try_single_pass_crates(request, &ctx, job_count, done_mask,
                                    object_paths, object_counts) != 0) {
        result = 1;
    }
    size_t remaining = 0;
    for (size_t i = 0; i < graph->node_count; i++)
        if (!done_mask[i]) remaining++;
    if (result != 0 || remaining == 0) {
        /* Either single-pass completed all crates or hit a deterministic error. */
    } else if (job_count <= 1) {
#endif
        /* Sequential fallback (also used for -j1 and non-POSIX hosts). */
        for (size_t oi = 0; oi < graph->node_count; oi++) {
            size_t i = oi;
            if (done_mask[i]) continue;
            const CfPkgPackageNode *node = &graph->nodes[i];
            char graph_path[CFPKG_PATH_MAX];
            if ((size_t)snprintf(graph_path, sizeof(graph_path), "%s/%s.graph",
                                 objects_dir, node->crate_name) >= sizeof(graph_path)) {
                snprintf(error, error_size, "object path is too long");
                result = 1;
                break;
            }
            if (cfpkg_rust_write_crate_graph(graph, request, node->crate_name, graph_path,
                                  error, error_size) != 0) {
                result = 1;
                break;
            }
            int parts = 0;
            if (rust_build_crate_parts(request, &ctx, i, graph_path, &parts) != 0) {
                result = 1;
                break;
            }
            object_counts[i] = (size_t)parts;
            for (int part = 0; part < parts; part++) {
                char object_path[CFPKG_PATH_MAX];
                char fingerprint_path[CFPKG_PATH_MAX];
                char fail_path[CFPKG_PATH_MAX];
                char path_error[128];
                if (rust_part_paths(objects_dir, node->crate_name, parts, part,
                                    object_path, sizeof(object_path),
                                    fingerprint_path, sizeof(fingerprint_path),
                                    fail_path, sizeof(fail_path), path_error,
                                    sizeof(path_error)) != 0) {
                    snprintf(error, error_size, "%s", path_error);
                    result = 1;
                    break;
                }
                object_paths[i * RUST_MAX_PARTS + part] = dup_cstr(object_path);
                if (!object_paths[i * RUST_MAX_PARTS + part]) {
                    snprintf(error, error_size, "out of memory");
                    result = 1;
                    break;
                }
            }
            if (result != 0) break;
        }
#ifndef _WIN32
    } else {
        unsigned char *state = (unsigned char *)calloc(
            graph->node_count ? graph->node_count : 1, 1);
        pid_t *pids = (pid_t *)calloc(
            graph->node_count ? graph->node_count : 1, sizeof(*pids));
        char **env_temps = (char **)calloc(
            graph->node_count ? graph->node_count : 1, sizeof(*env_temps));
        char **result_temps = (char **)calloc(
            graph->node_count ? graph->node_count : 1, sizeof(*result_temps));
        if (!state || !pids || !env_temps || !result_temps) {
            free(state); free(pids); free(env_temps); free(result_temps);
            snprintf(error, error_size, "out of memory");
            result = 1;
        } else {
            for (size_t i = 0; i < graph->node_count; i++)
                if (done_mask[i]) state[i] = 2;
            int running = 0;
            int aborted = 0;
            pid_t parent_pid = getpid();
            for (;;) {
                if (!aborted) {
                    while (running < job_count) {
                        /* All crates compile directly from .rs sources without
                         * consuming dependency .o files, so every unbuilt crate
                         * is immediately ready; start higher-layer/larger crates
                         * first to minimize tail latency. */
                        size_t pick = graph->node_count;
                        int respect_deps = ctx.cache_enabled && graph->node_count <= 3;
                        for (size_t i = graph->node_count; i-- > 0;) {
                            if (state[i] != 0) continue;
                            if (respect_deps) {
                                const CfPkgPackageNode *node = &graph->nodes[i];
                                int ready = 1;
                                for (size_t d = 0; d < node->dep_count; d++) {
                                    size_t dep = find_graph_node(graph, node->dep_names[d]);
                                    if (dep < graph->node_count && dep != i &&
                                        state[dep] != 2) {
                                        ready = 0;
                                        break;
                                    }
                                }
                                if (!ready) continue;
                            }
                            pick = i;
                            break;
                        }
                        if (pick == graph->node_count) break;
                        const CfPkgPackageNode *node = &graph->nodes[pick];
                        char graph_path[CFPKG_PATH_MAX];
                        if ((size_t)snprintf(graph_path, sizeof(graph_path),
                                             "%s/%s.graph", objects_dir,
                                             node->crate_name) >= sizeof(graph_path)) {
                            snprintf(error, error_size, "object path is too long");
                            result = 1;
                            aborted = 1;
                            break;
                        }
                        if (cfpkg_rust_write_crate_graph(graph, request, node->crate_name,
                                              graph_path, error, error_size) != 0) {
                            result = 1;
                            aborted = 1;
                            break;
                        }
                        char env_tmp[CFPKG_PATH_MAX + 80];
                        char res_tmp[CFPKG_PATH_MAX + 80];
                        env_tmp[0] = '\0';
                        snprintf(res_tmp, sizeof(res_tmp), "%s/.res.%ld.%zu",
                                 objects_dir, (long)parent_pid, pick);
                        if (request->rust_env_depfile && request->rust_env_depfile[0])
                            snprintf(env_tmp, sizeof(env_tmp), "%s/.dep.%ld.%zu",
                                     objects_dir, (long)parent_pid, pick);
                        remove(res_tmp);
                        if (env_tmp[0]) remove(env_tmp);
                        pid_t pid = fork();
                        if (pid < 0) {
                            snprintf(error, error_size, "cannot fork: %s",
                                     strerror(errno));
                            result = 1;
                            aborted = 1;
                            break;
                        }
                        if (pid == 0) {
                            CfPkgBuildRequest child_req = *request;
                            if (env_tmp[0]) child_req.rust_env_depfile = env_tmp;
                            int parts = 0;
                            int rc = rust_build_crate_parts(&child_req, &ctx, pick,
                                                            graph_path, &parts);
                            if (rc == 0) {
                                char buf[32];
                                int n = snprintf(buf, sizeof(buf), "%d\n", parts);
                                char werr[128];
                                if (n > 0)
                                    (void)cfpkg_write_file(res_tmp, buf, (size_t)n,
                                                           werr, sizeof(werr));
                            }
                            fflush(NULL);
                            _exit(rc == 0 ? 0 : 1);
                        }
                        state[pick] = 1;
                        pids[pick] = pid;
                        if (env_tmp[0]) env_temps[pick] = dup_cstr(env_tmp);
                        result_temps[pick] = dup_cstr(res_tmp);
                        running++;
                    }
                }
                if (running == 0) break;
                int wstatus = 0;
                pid_t done = waitpid(-1, &wstatus, 0);
                if (done < 0) {
                    if (errno == EINTR) continue;
                    snprintf(error, error_size, "wait failed: %s",
                             strerror(errno));
                    result = 1;
                    break;
                }
                size_t di = graph->node_count;
                for (size_t i = 0; i < graph->node_count; i++)
                    if (state[i] == 1 && pids[i] == done) { di = i; break; }
                if (di == graph->node_count) continue;
                running--;
                int rc = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus)
                         : WIFSIGNALED(wstatus) ? 128 + WTERMSIG(wstatus) : 1;
                if (env_temps[di]) {
                    rust_append_env_dep(env_temps[di], request->rust_env_depfile);
                    remove(env_temps[di]);
                    free(env_temps[di]);
                    env_temps[di] = NULL;
                }
                if (rc == 0) {
                    int parts = 0;
                    char *data = NULL;
                    size_t dlen = 0;
                    char rerr[128];
                    if (result_temps[di] &&
                        cfpkg_read_file(result_temps[di], &data, &dlen,
                                        rerr, sizeof(rerr)) == 0) {
                        parts = atoi(data);
                        free(data);
                    }
                    if (parts < 1 || parts > RUST_MAX_PARTS) {
                        snprintf(error, error_size,
                                 "worker for crate '%s' returned no part count",
                                 graph->nodes[di].crate_name);
                        state[di] = 3;
                        result = 1;
                        aborted = 1;
                    } else {
                        object_counts[di] = (size_t)parts;
                        const CfPkgPackageNode *node = &graph->nodes[di];
                        for (int part = 0; part < parts; part++) {
                            char object_path[CFPKG_PATH_MAX];
                            char fingerprint_path[CFPKG_PATH_MAX];
                            char fail_path[CFPKG_PATH_MAX];
                            char path_error[128];
                            if (rust_part_paths(objects_dir, node->crate_name,
                                                parts, part, object_path,
                                                sizeof(object_path),
                                                fingerprint_path,
                                                sizeof(fingerprint_path),
                                                fail_path, sizeof(fail_path),
                                                path_error,
                                                sizeof(path_error)) != 0) {
                                snprintf(error, error_size, "%s", path_error);
                                result = 1;
                                aborted = 1;
                                state[di] = 3;
                                break;
                            }
                            object_paths[di * RUST_MAX_PARTS + part] =
                                dup_cstr(object_path);
                            if (!object_paths[di * RUST_MAX_PARTS + part]) {
                                snprintf(error, error_size, "out of memory");
                                result = 1;
                                aborted = 1;
                                state[di] = 3;
                                break;
                            }
                        }
                        if (state[di] != 3) state[di] = 2;
                    }
                } else {
                    state[di] = 3;
                    result = 1;
                    aborted = 1;
                }
                if (result_temps[di]) {
                    remove(result_temps[di]);
                    free(result_temps[di]);
                    result_temps[di] = NULL;
                }
            }
            for (size_t i = 0; i < graph->node_count; i++) {
                if (env_temps[i] && state[i] == 1) {
                    /* Child still running after an abort: leave cleanup to it/an
                     * explicit wait below; waitpid loop normally reaps all. */
                }
                free(env_temps[i]);
                if (result_temps[i]) remove(result_temps[i]);
                free(result_temps[i]);
            }
            /* Reap any running workers if the loop exited on an error. */
            for (size_t i = 0; i < graph->node_count; i++) {
                if (state[i] == 1 && pids[i] > 0) {
                    int st = 0;
                    while (waitpid(pids[i], &st, 0) < 0 && errno == EINTR) {}
                }
            }
            free(state);
            free(pids);
            free(env_temps);
            free(result_temps);
        }
    }
#endif
    if (result == 0) {
        size_t argc = 0;
        link_argv[argc++] = (char *)request->cfabric_path;
        link_argv[argc++] = (char *)"--rust-core";
        link_argv[argc++] = (char *)"-o";
        link_argv[argc++] = (char *)request->output_path;
        for (size_t i = 0; i < graph->node_count; i++)
            for (size_t part = 0; part < object_counts[i]; part++)
                link_argv[argc++] = object_paths[i * RUST_MAX_PARTS + part];
        link_argv[argc] = NULL;
        int status = run_with_request_env(link_argv, request);
        if (status < 0) {
            snprintf(error, error_size, "failed to start cfabric");
            result = 1;
        } else {
            result = status;
        }
    }
    free(done_mask);
    for (size_t i = 0; i < graph->node_count * RUST_MAX_PARTS; i++)
        free(object_paths[i]);
    free(object_paths);
    free(object_counts);
    free(link_argv);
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
        if (cfpkg_rust_write_crate_graph(graph, request, NULL, graph_path, error, error_size) != 0)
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

    if (use_graph && !request->check_only && !request->watch &&
        (test_mode ||
         !(request->build_kind && !strcmp(request->build_kind, "lib"))) &&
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
    argc = cfpkg_append_check_flags(argv, argc, request, max_errors_arg,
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

    char *captured = NULL;
    size_t captured_len = 0;
    int status = 0;
    if (request->failure_cache_path && request->failure_cache_path[0] &&
        rust_load_failure(request->failure_cache_path, "build", &status,
                          &captured, &captured_len)) {
        fprintf(stderr,
                "cfpkg: note: reusing cached %s for '%s' "
                "(use --no-cache to recompile)\n",
                status == 0 ? "frontend result" : "failure",
                manifest->name);
        if (captured_len) fwrite(captured, 1, captured_len, stderr);
        fflush(stderr);
        free(captured);
        free(argv);
        for (size_t i = 0; i < feature_count; i++) free(feature_args[i]);
        free(feature_args);
        if (status == 0 && !request->check_only) {
            /* Only successful check-only results are cached in this slot. */
        }
        return status;
    }
    if (request->failure_cache_path && request->failure_cache_path[0])
        remove(request->failure_cache_path);
    status = run_with_request_env_capture(argv, request, &captured,
                                          &captured_len);
    free(argv);
    for (size_t i = 0; i < feature_count; i++) free(feature_args[i]);
    free(feature_args);
    if (status < 0) {
        free(captured);
        if (error && error_size)
            snprintf(error, error_size, "failed to start cfabric");
        return 1;
    }
    if (status != 0) {
        if (request->failure_cache_path && request->failure_cache_path[0] &&
            status > 0)
            rust_store_failure(request->failure_cache_path, "build", status,
                               captured, captured_len);
        free(captured);
        return status;
    }
    if (request->failure_cache_path && request->failure_cache_path[0] &&
        request->cache_success_result)
        rust_store_failure(request->failure_cache_path, "build", 0,
                           captured, captured_len);
    free(captured);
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
