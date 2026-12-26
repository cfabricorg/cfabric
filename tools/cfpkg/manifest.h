#ifndef CFPKG_MANIFEST_H
#define CFPKG_MANIFEST_H

#include <stddef.h>

typedef struct CfPkgProfile {
    char *name;
    int debug;
    int debug_set;
    char **flags;
    size_t flag_count;
} CfPkgProfile;

typedef struct {
    char *name;
    char *path;
    char *package; /* optional real package name (dependency rename) */
    int optional;
    int default_features;
    char **features;
    size_t feature_count;
} CfPkgDependency;

typedef struct {
    char *name;
    char **members;
    size_t member_count;
    char *description, *category;
    char **requires, **conflicts;
    size_t require_count, conflict_count;
} CfPkgFeature;

typedef struct {
    char *name;
    char *path;
} CfPkgBinary;

typedef struct CfPkgTarget {
    char *name;
    char *backend;
    char **flags;
    size_t flag_count;
    char **runner;
    size_t runner_count;
} CfPkgTarget;

typedef struct {
    char **members;
    size_t member_count;
    char **exclude;
    size_t exclude_count;
    char **default_members;
    size_t default_member_count;
} CfPkgWorkspace;

typedef struct CfPkgManifest {
    char *name;
    char *version;
    char *language;
    char *kind;
    char **pkg_config;
    size_t pkg_config_count;
    char **frameworks;
    size_t framework_count;
    int use_cargo;     /* explicit package.toolchain = "cargo" */
    int use_cc;       /* native host compiler graph */
    int use_make;      /* explicit package.toolchain = "make" */
    int use_configure; /* explicit package.toolchain = "configure" */
    int use_meson;     /* explicit package.toolchain = "meson" */
    int use_cmake;     /* explicit package.toolchain = "cmake" */
    char *build_script_path; /* explicit build script path, or NULL */
    int build_disabled;      /* package.build = false */
    char *bin_name; /* first binary target (compat mirror) */
    char *bin_path;
    char *lib_name;
    char *lib_path;
    CfPkgBinary *bins;
    size_t bin_count;
    int has_lib;
    CfPkgDependency *dependencies;
    size_t dependency_count;
    CfPkgDependency *dev_dependencies;
    size_t dev_dependency_count;
    CfPkgFeature *features;
    size_t feature_count;
    CfPkgTarget *targets;
    size_t target_count;
    CfPkgProfile *profiles;
    size_t profile_count;
    int has_package;
    int has_workspace;
    CfPkgWorkspace workspace;
} CfPkgManifest;

typedef struct CfPkgManifestError {
    int line;
    int column;
    char message[240];
} CfPkgManifestError;

/* Parse and strictly validate a cfabric.toml document. Returns 0 on success
 * and stores an allocated manifest in *out. On failure returns -1 and fills
 * *error; *out is unchanged. */
int cfpkg_manifest_parse(const char *source, size_t length,
                         CfPkgManifest **out, CfPkgManifestError *error);
void cfpkg_manifest_free(CfPkgManifest *manifest);

const CfPkgProfile *cfpkg_manifest_find_profile(const CfPkgManifest *manifest,
                                                const char *name);
const CfPkgFeature *cfpkg_manifest_find_feature(const CfPkgManifest *manifest,
                                                const char *name);
const CfPkgTarget *cfpkg_manifest_find_target(const CfPkgManifest *manifest,
                                              const char *name);

int cfpkg_valid_package_name(const char *name);
int cfpkg_valid_semver(const char *version);

#endif
