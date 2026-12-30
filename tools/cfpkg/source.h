#ifndef CFPKG_SOURCE_H
#define CFPKG_SOURCE_H

#include "manifest.h"

#include <stddef.h>

/* True when version satisfies a Cargo-style requirement (caret default,
 * comparison operators, comma-separated clauses, wildcard). */
int cfpkg_version_matches_req(const char *version, const char *req);

/* True when a Cargo target selector (cfg(...), triple, or cfg(...) && ...) matches the host. */
int cfpkg_cargo_target_matches_host(const char *raw_key, size_t raw_len);

/* Resolve a dependency source to a local crate directory. Path dependencies
 * are relative to manifest_dir; registry and git lookups search vendor/ and
 * read-only cfpkg/cargo caches relative to workspace_base. */
int cfpkg_resolve_dependency(const char *workspace_base, const char *manifest_dir,
                             const CfPkgDependency *dep,
                             char **out_root, char **out_source_kind,
                             char **out_git_url, char **out_git_rev,
                             char *error, size_t error_size);

/* Load the package manifest or, when absent, a Cargo.toml as a library manifest. */
int cfpkg_load_crate_manifest(const char *root, CfPkgManifest **out,
                              char *error, size_t error_size);

#endif
