/* Shared CFabric inline-cache entry core.
 *
 * A frontend owns cache slots (static IC pool or small direct-mapped operator
 * cache). On a key miss the core calls the frontend's resolver once and stores
 * the result for later hits. */

#include "ic_core.h"

typedef void *(*CfRtICResolver)(uint64_t key1, uint64_t key2);

void *cfrt_ic_get(void *entry_handle, uint64_t key1, uint64_t key2,
                  void *resolver_handle) {
    CfRtICEntry *entry = (CfRtICEntry *)entry_handle;
    if (!entry || !resolver_handle) abort();
    if (entry->valid && entry->key1 == key1 && entry->key2 == key2)
        return entry->value;
    void *value = ((CfRtICResolver)resolver_handle)(key1, key2);
    entry->key1 = key1;
    entry->key2 = key2;
    entry->value = value;
    entry->valid = 1u;
    return value;
}

void cfrt_ic_clear(void *entry_handle) {
    CfRtICEntry *entry = (CfRtICEntry *)entry_handle;
    if (entry) entry->valid = 0u;
}
