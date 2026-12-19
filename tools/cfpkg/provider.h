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

typedef struct CfPkgPackageNode {
    const char *crate_name;    /* normalized Rust identifier (dash -> underscore) */
    const char *package_name;
    const char *version;
    const char *language;
    const char *root;          /* absolute package root directory */
    const char *source_path;   /* absolute crate root source file */
    const struct CfPkgManifest *manifest;
    const char *const *dep_names; /* normalized crate names of direct deps */
    size_t dep_count;
} CfPkgPackageNode;

typedef struct CfPkgPackageGraph {
    const CfPkgPackageNode *nodes;
    size_t node_count;
    size_t root_index;
} CfPkgPackageGraph;

typedef struct CfPkgProvider {
    const char *language;    /* stable lowercase id: "rust", "vala", "v" */
    const char *description; /* human-readable summary */
    /* Validate language-specific manifest constraints. Returns 0 on success,
     * -1 with a message in error on failure. */
    int (*validate)(const struct CfPkgManifest *manifest, char *error,
                    size_t error_size);
    /* Build an executable at output_path (relative to the package root).
     * Returns 0 on success; returns the compiler's exit status on failure, or
     * 1 with error set for tool errors. */
    int (*build)(const struct CfPkgManifest *manifest,
                 const struct CfPkgProfile *profile,
                 const CfPkgPackageGraph *graph, const char *cfabric_path,
                 const char *output_path, char *error, size_t error_size);
} CfPkgProvider;

#define CFPKG_PROVIDER_MAX 16

/* Clear the registry. Intended for tests and future process-level setup. */
void cfpkg_provider_registry_reset(void);

/* Register a provider descriptor. The struct must outlive the registry.
 * Returns 0 on success. Returns -1 for invalid arguments, duplicate language
 * ids, or a full registry. */
int cfpkg_provider_register(const CfPkgProvider *provider);

/* Look up a provider by language id; NULL when unknown. */
const CfPkgProvider *cfpkg_provider_find(const char *language);

size_t cfpkg_provider_count(void);
const CfPkgProvider *cfpkg_provider_at(size_t index);

#endif
