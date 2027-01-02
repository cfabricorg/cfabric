/* Provider interface for cfpkg.
 *
 * M0 only carries provider metadata; source discovery, compiler flags,
 * features, artifacts and tests are added to this struct as their milestones
 * land. The registry is intentionally small and static-lifetime: providers are
 * compile-time descriptors, not heap objects. */
#ifndef CFPKG_PROVIDER_H
#define CFPKG_PROVIDER_H

#include <stddef.h>

struct CfPkgManifest;
struct CfPkgProfile;
struct CfPkgTarget;

typedef struct CfPkgPackageNode {
    size_t import_len; /* nonzero for versioned IDs: source name prefix length */
    const char *crate_name;    /* normalized Rust identifier (dash -> underscore) */
    const char *package_name;
    const char *version;
    const char *language;
    const char *root;          /* absolute package root directory */
    const char *source_path;   /* absolute crate root source file */
    const char *source_kind;   /* "path", "registry" or "git" */
    const char *source_git;    /* git URL/source for git deps, else NULL */
    const char *source_rev;    /* resolved git revision, else NULL */
    int is_lib;                /* library crate node (vs binary root) */
    const struct CfPkgManifest *manifest;
    const char *const *dep_names; /* normalized crate names of direct deps */
    const char *const *dep_package_names; /* package names for direct deps */
    const char **features; /* active feature names for this crate */
    size_t dep_count;
    size_t feature_count;
} CfPkgPackageNode;

typedef struct CfPkgPackageGraph {
    const CfPkgPackageNode *nodes;
    size_t node_count;
    size_t root_index;
    /* Enabled proc-macro dependency crate names (emulated by the Rust frontend,
     * not present as compiled crate-graph nodes). */
    const char *const *proc_macro_names;
    size_t proc_macro_count;
} CfPkgPackageGraph;

typedef struct CfPkgBuildRequest {
    const struct CfPkgManifest *manifest;
    const struct CfPkgProfile *profile;
    const CfPkgPackageGraph *graph;
    const char *const *features;
    size_t feature_count;
    const struct CfPkgTarget *target;
    const char *cfabric_path;
    const char *cfabric_hash; /* compiler content digest, NULL if unreadable */
    const char *target_dir;  /* absolute package/workspace target directory */
    const char *output_path; /* NULL when check_only is set */
    const char *build_kind;  /* "bin" or "lib" */
    const char *build_name;  /* selected target name */
    const char *build_path;  /* selected target source path, relative to package */
    const char *const *extra_cfgs; /* build-script --cfg values */
    const char *const *extra_cfg_crates; /* owning crate per extra cfg */
    size_t extra_cfg_count;
    const char *const *env_names;  /* build-script rustc-env values */
    const char *const *env_values;
    const char *const *env_crates; /* owning crate name per env entry */
    size_t env_count;
    /* Environment variables referenced by env!/option_env! in previous
     * builds (names + current value hashes) so per-crate caches and object
     * cache keys invalidate when their values change. */
    const char *const *env_dep_names;
    const char *const *env_dep_hashes;
    size_t env_dep_count;
    /* Optional file path passed to the Rust compiler as CF_RUST_ENV_DEPFILE;
     * cfabric appends every env!/option_env! variable it expands. */
    const char *rust_env_depfile;
    /* Per-graph-node closure hashes (crate tree + features + deps), used by
     * the Rust provider to key per-crate object caches. */
    const char *const *node_hashes;
    int check_only;
    int test_mode;
    /* Shared frontend-development options forwarded to cfabric. */
    const char *check_stop_after;
    const char *diag_format;
    const char *filter_file;
    const char *filter_unit;
    const char *filter_symbol;
    int max_errors;
    int recover_check;
    int check_no_cache;
    const char *trace_unit;
    const char *probe_unit;
    const char *probe_file;
    int trace_resolution;
    /* Optional per-crate check cache integration (Rust provider). */
    const char *const *trusted_crates;
    size_t trusted_crate_count;
    const char *check_status_path;
    /* Optional failed-frontend-result cache path (non-split builds/checks). */
    const char *failure_cache_path;
    int cache_success_result; /* cache successful check-only dev results too */
    int jobs; /* <=0: auto ($CFPKG_JOBS or CPU count) */
    int watch;
} CfPkgBuildRequest;

typedef struct CfPkgProvider {
    const char *language;          /* stable lowercase id: "rust", "python", "vala", "v" */
    const char *description;       /* human-readable summary */
    const char *source_ext;        /* primary source extension: ".rs", ".py" */
    const char *default_bin_path;  /* default binary root: "src/main.rs", "src/main.py" */
    const char *default_lib_path;  /* default library root: "src/lib.rs", "src/lib.py" */
    const char *default_bin_dir;   /* default multi-bin directory: "src/bin" */
    const char *build_script_name; /* auto-detected build script: "build.rs" or NULL */
    const char *bin_template;      /* scaffold binary template source */
    const char *lib_template;      /* scaffold library template source */
    int native_lib_object;        /* supports -c for native library roots */
    /* Validate language-specific manifest constraints. Returns 0 on success,
     * -1 with a message in error on failure. */
    int (*validate)(const struct CfPkgManifest *manifest, int test_mode,
                    char *error, size_t error_size);
    /* Build an executable or library object at output_path (relative to the package root), or
     * typecheck when check_only is set. Returns 0 on success; returns the
     * compiler's exit status on failure, or 1 with error set for tool errors. */
    int (*build)(const CfPkgBuildRequest *request, char *error,
                 size_t error_size);
} CfPkgProvider;

#define CFPKG_PROVIDER_MAX 64

/* Clear the registry. Intended for tests and future process-level setup. */
void cfpkg_provider_registry_reset(void);

/* Register a provider descriptor. The struct must outlive the registry.
 * Returns 0 on success. Returns -1 for invalid arguments, duplicate language
 * ids, or a full registry. */
int cfpkg_provider_register(const CfPkgProvider *provider);

/* Append shared frontend-development check flags (--stop-after, --diag-format,
 * filters, recovery/error budget) to a provider command line. Returns the new
 * argv count. max_errors_buf stores the --max-errors value when needed. */
size_t cfpkg_append_check_flags(char **argv, size_t argc,
                                const CfPkgBuildRequest *request,
                                char *max_errors_buf,
                                size_t max_errors_buf_size);

/* Look up a provider by language id; NULL when unknown. */
const CfPkgProvider *cfpkg_provider_find(const char *language);

/* Compiler language metadata, independent of provider registration. */
const char *cfpkg_language_name(const char *language);
const char *cfpkg_language_ext(const char *language);
void cfpkg_register_generic_providers(void);

size_t cfpkg_provider_count(void);
const CfPkgProvider *cfpkg_provider_at(size_t index);

#endif
