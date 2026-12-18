/* Shared inline-cache entry layout.  Frontends embed this struct for each
 * cache slot and call cfrt_ic_get()/cfrt_ic_clear() from the dispatch core. */
#ifndef CF_RT_IC_CORE_H
#define CF_RT_IC_CORE_H

typedef struct CfRtICEntry {
    uint64_t key1;
    uint64_t key2;
    void *value;
    uint32_t valid;
    uint64_t key1_b;
    uint64_t key2_b;
    void *value_b;
    uint32_t valid_b;
} CfRtICEntry;

/* Inline two-way hit check shared by frontends that embed this layout; misses
 * still go through the CORE cfrt_ic_get() resolver path. */
static void *cf_rt_ic_lookup(const CfRtICEntry *entry, uint64_t key1, uint64_t key2) {
    if (!entry) return 0;
    if (entry->valid && entry->key1 == key1 && entry->key2 == key2)
        return entry->value;
    if (entry->valid_b && entry->key1_b == key1 && entry->key2_b == key2)
        return entry->value_b;
    return 0;
}

#endif
