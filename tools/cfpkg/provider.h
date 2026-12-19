/* Provider interface for cfpkg.
 *
 * M0 only carries provider metadata; source discovery, compiler flags,
 * features, artifacts and tests are added to this struct as their milestones
 * land. The registry is intentionally small and static-lifetime: providers are
 * compile-time descriptors, not heap objects. */
#ifndef CFPKG_PROVIDER_H
#define CFPKG_PROVIDER_H

#include <stddef.h>

typedef struct CfPkgProvider {
    const char *language;    /* stable lowercase id: "rust", "vala", "v" */
    const char *description; /* human-readable summary */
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
