/* Shared CFabric two-way inline-cache entry core.
 *
 * A frontend owns cache slots (static IC pool or small direct-mapped operator
 * cache). Each slot keeps a primary and secondary key/value pair; on a miss
 * the core calls the frontend's resolver once and stores the result, while a
 * secondary hit is promoted to primary. */

#include "ic_core.h"

typedef void *(*CfRtICResolver)(uint64_t key1, uint64_t key2);

void *cfrt_ic_get(void *entry_handle, uint64_t key1, uint64_t key2,
                  void *resolver_handle) {
    CfRtICEntry *entry = (CfRtICEntry *)entry_handle;
    if (!entry || !resolver_handle) abort();
    if (entry->valid && entry->key1 == key1 && entry->key2 == key2)
        return entry->value;
    if (entry->valid_b && entry->key1_b == key1 && entry->key2_b == key2) {
        /* Promote the secondary hit to primary so hot sites stay 2-way. */
        uint64_t ok1 = entry->key1, ok2 = entry->key2;
        void *ov = entry->value;
        uint32_t ovalid = entry->valid;
        entry->key1 = entry->key1_b;
        entry->key2 = entry->key2_b;
        entry->value = entry->value_b;
        entry->valid = 1u;
        entry->key1_b = ok1;
        entry->key2_b = ok2;
        entry->value_b = ov;
        entry->valid_b = ovalid;
        return entry->value;
    }
    void *value = ((CfRtICResolver)resolver_handle)(key1, key2);
    if (entry->valid) {
        entry->key1_b = entry->key1;
        entry->key2_b = entry->key2;
        entry->value_b = entry->value;
        entry->valid_b = 1u;
    }
    entry->key1 = key1;
    entry->key2 = key2;
    entry->value = value;
    entry->valid = 1u;
    return value;
}

void cfrt_ic_clear(void *entry_handle) {
    CfRtICEntry *entry = (CfRtICEntry *)entry_handle;
    if (!entry) return;
    entry->valid = 0u;
    entry->valid_b = 0u;
}
