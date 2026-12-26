#ifndef CF_X64_IMPORTS_H
#define CF_X64_IMPORTS_H

#include "cfabric_ir.h"

/* All three image formats allow 512 imports. Borrow the names until image
 * emission finishes and keep the hash table at most half full. */
#define X64_MAX_IMPORTS 512u
typedef struct {
    const char *names[X64_MAX_IMPORTS];
    uint16_t slots[2 * X64_MAX_IMPORTS]; /* one-based indices */
    uint32_t count;
} X64Imports;

static inline unsigned x64_import_slot(const X64Imports *im, const char *name) {
    unsigned mask = 2 * X64_MAX_IMPORTS - 1;
    unsigned slot = cf_str_hash(cf_str_cstr(name)) & mask;
    while (im->slots[slot] && strcmp(im->names[im->slots[slot] - 1], name))
        slot = (slot + 1) & mask;
    return slot;
}

static inline int x64_import_find(const X64Imports *im, const char *name) {
    return (int)im->slots[x64_import_slot(im, name)] - 1;
}

static inline uint32_t x64_import_add(X64Imports *im, const char *name) {
    unsigned slot = x64_import_slot(im, name);
    if (im->slots[slot]) return im->slots[slot] - 1;
    if (im->count == X64_MAX_IMPORTS) cf_die(0, "too many x86-64 imports (max %u)", X64_MAX_IMPORTS);
    uint32_t id = im->count++;
    im->names[id] = name;
    im->slots[slot] = (uint16_t)(id + 1);
    return id;
}

void cf_x64_collect_imports(X64Imports *im, const char *(*spelling)(const char *));

#endif
