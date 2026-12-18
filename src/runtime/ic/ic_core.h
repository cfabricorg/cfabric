/* Shared inline-cache entry layout.  Frontends embed this struct for each
 * cache slot and call cfrt_ic_get()/cfrt_ic_clear() from the dispatch core. */
#ifndef CF_RT_IC_CORE_H
#define CF_RT_IC_CORE_H

typedef struct CfRtICEntry {
    uint64_t key1;
    uint64_t key2;
    void *value;
    uint32_t valid;
} CfRtICEntry;

#endif
