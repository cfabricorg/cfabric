/* Shared CFabric ordered map core.
 *
 * One CORE runtime implementation of an insertion-ordered hash map. Keys and
 * values are opaque fixed-size byte cells; the language supplies hash and
 * equality callbacks over pointers to key cells. Arrays preserve insertion
 * order while an open-addressed slot array provides average O(1) lookup. */

typedef struct CfRtOMap CfRtOMap;
typedef uint64_t (*CfRtOMapHashFn)(const void *key);
typedef int (*CfRtOMapEqFn)(const void *a, const void *b);

struct CfRtOMap {
    size_t key_size;
    size_t val_size;
    size_t count;
    size_t cap;
    size_t hcap;
    unsigned char *keys;
    unsigned char *vals;
    uint64_t *hashes;
    int *slots;
    CfRtOMapHashFn hash;
    CfRtOMapEqFn eq;
};

static void cf_omap_rehash(CfRtOMap *map, size_t hcap) {
    int *slots = (int *)calloc(hcap, sizeof(int));
    if (!slots) abort();
    size_t mask = hcap - 1u;
    for (size_t i = 0; i < map->count; i++) {
        size_t s = (size_t)(map->hashes[i] & (uint64_t)mask);
        while (slots[s]) s = (s + 1u) & mask;
        slots[s] = (int)i + 1;
    }
    free(map->slots);
    map->slots = slots;
    map->hcap = hcap;
}

static void cf_omap_grow(CfRtOMap *map, size_t need) {
    if (need > map->cap) {
        size_t ncap = map->cap ? map->cap : 4u;
        while (ncap < need) ncap *= 2u;
        unsigned char *keys = (unsigned char *)realloc(map->keys, ncap * map->key_size);
        if (!keys) abort();
        map->keys = keys;
        unsigned char *vals = (unsigned char *)realloc(map->vals, ncap * map->val_size);
        if (!vals) abort();
        map->vals = vals;
        uint64_t *hashes = (uint64_t *)realloc(map->hashes, ncap * sizeof(uint64_t));
        if (!hashes) abort();
        map->hashes = hashes;
        map->cap = ncap;
    }
    if (need * 2u > map->hcap) {
        size_t hcap = map->hcap ? map->hcap : 8u;
        while (need * 2u > hcap) hcap *= 2u;
        cf_omap_rehash(map, hcap);
    }
}

static long cf_omap_find_hashed(const CfRtOMap *map, const unsigned char *key,
                                uint64_t hash) {
    if (!map || map->hcap == 0u) return -1;
    size_t mask = map->hcap - 1u;
    size_t s = (size_t)(hash & (uint64_t)mask);
    while (map->slots[s]) {
        size_t i = (size_t)map->slots[s] - 1u;
        if (map->hashes[i] == hash &&
            map->eq(map->keys + i * map->key_size, key))
            return (long)i;
        s = (s + 1u) & mask;
    }
    return -1;
}

void *cfrt_omap_create(uint64_t key_size, uint64_t val_size,
                       void *hash_fn, void *eq_fn) {
    if (!key_size || !val_size || !hash_fn || !eq_fn) abort();
    CfRtOMap *map = (CfRtOMap *)calloc(1u, sizeof(CfRtOMap));
    if (!map) abort();
    map->key_size = (size_t)key_size;
    map->val_size = (size_t)val_size;
    map->hash = (CfRtOMapHashFn)hash_fn;
    map->eq = (CfRtOMapEqFn)eq_fn;
    return map;
}

void cfrt_omap_free(void *handle) {
    CfRtOMap *map = (CfRtOMap *)handle;
    if (!map) return;
    free(map->keys);
    free(map->vals);
    free(map->hashes);
    free(map->slots);
    free(map);
}

void *cfrt_omap_get(void *handle, const void *key) {
    CfRtOMap *map = (CfRtOMap *)handle;
    if (!map || !key) return 0;
    if (map->count == 0u) return 0;
    uint64_t hash = (uint64_t)map->hash(key);
    long i = cf_omap_find_hashed(map, (const unsigned char *)key, hash);
    return i >= 0 ? (void *)(map->vals + (size_t)i * map->val_size) : 0;
}

void *cfrt_omap_set(void *handle, const void *key, const void *value) {
    CfRtOMap *map = (CfRtOMap *)handle;
    if (!map || !key || !value) abort();
    uint64_t hash = (uint64_t)map->hash(key);
    long found = cf_omap_find_hashed(map, (const unsigned char *)key, hash);
    if (found >= 0) {
        unsigned char *dst = map->vals + (size_t)found * map->val_size;
        memcpy(dst, value, map->val_size);
        return (void *)dst;
    }
    cf_omap_grow(map, map->count + 1u);
    size_t idx = map->count++;
    unsigned char *kdst = map->keys + idx * map->key_size;
    unsigned char *vdst = map->vals + idx * map->val_size;
    memcpy(kdst, key, map->key_size);
    memcpy(vdst, value, map->val_size);
    map->hashes[idx] = hash;
    size_t mask = map->hcap - 1u;
    size_t s = (size_t)(hash & (uint64_t)mask);
    while (map->slots[s]) s = (s + 1u) & mask;
    map->slots[s] = (int)idx + 1;
    return (void *)vdst;
}

uint64_t cfrt_omap_count(void *handle) {
    CfRtOMap *map = (CfRtOMap *)handle;
    return map ? (uint64_t)map->count : 0u;
}

void *cfrt_omap_key_at(void *handle, uint64_t index) {
    CfRtOMap *map = (CfRtOMap *)handle;
    if (!map || index >= map->count) return 0;
    return (void *)(map->keys + (size_t)index * map->key_size);
}

void *cfrt_omap_val_at(void *handle, uint64_t index) {
    CfRtOMap *map = (CfRtOMap *)handle;
    if (!map || index >= map->count) return 0;
    return (void *)(map->vals + (size_t)index * map->val_size);
}

static uint64_t cf_omap_u64_hash(const void *key) {
    uint64_t x = *(const uint64_t *)key;
    return x * 11400714819323198485ull;
}

static int cf_omap_u64_eq(const void *a, const void *b) {
    return *(const uint64_t *)a == *(const uint64_t *)b;
}

void *cfrt_omap_u64_create(void) {
    return cfrt_omap_create(8u, 8u, cf_omap_u64_hash, cf_omap_u64_eq);
}
