#ifndef CF_NAMES_H
#define CF_NAMES_H

#include "cfabric_ir.h"
#include <stdlib.h>

/* Insert-only index of borrowed, NUL-terminated names. A scope separates
 * independent namespaces. The caller owns the names and their output order. */
typedef struct {
    const char *name;
    uint32_t scope, id;
} CfNameEntry;

typedef struct {
    CfNameEntry *slots;
    size_t count, capacity;
} CfNames;

static inline void cf_names_free(CfNames *names) {
    free(names->slots);
    *names = (CfNames){0};
}

static inline CfNameEntry *cf_names_slot(const CfNames *names, uint32_t scope, CfStr name) {
    size_t mask = names->capacity - 1;
    size_t i = (cf_str_hash(name) ^ (scope * 2654435761u)) & mask;
    for (;;) {
        CfNameEntry *e = &names->slots[i];
        if (!e->name || (e->scope == scope && cf_str_eq(cf_str_cstr(e->name), name))) return e;
        i = (i + 1) & mask;
    }
}

static inline uint32_t cf_names_find(const CfNames *names, uint32_t scope, CfStr name) {
    if (!names->count) return UINT32_MAX;
    const CfNameEntry *e = cf_names_slot(names, scope, name);
    return e->name ? e->id : UINT32_MAX;
}

/* Return the first ID assigned to this name. UINT32_MAX denotes a miss. */
static inline uint32_t cf_names_add(CfNames *names, uint32_t scope, const char *name, uint32_t id) {
    if (names->count >= names->capacity - names->capacity / 4) {
        size_t old = names->capacity;
        if (old > SIZE_MAX / 2 / sizeof(CfNameEntry)) cf_die(0, "name index too large");
        size_t capacity = old ? old * 2 : 16;
        CfNameEntry *slots = calloc(capacity, sizeof(*slots));
        if (!slots) cf_die(0, "cannot allocate name index");
        CfNameEntry *prev = names->slots;
        names->slots = slots;
        names->capacity = capacity;
        for (size_t i = 0; i < old; i++)
            if (prev[i].name)
                *cf_names_slot(names, prev[i].scope, cf_str_cstr(prev[i].name)) = prev[i];
        free(prev);
    }
    CfNameEntry *e = cf_names_slot(names, scope, cf_str_cstr(name));
    if (e->name) return e->id;
    *e = (CfNameEntry){name, scope, id};
    names->count++;
    return id;
}

#endif
