#ifndef CF_X64_ELF_H
#define CF_X64_ELF_H

#include "cfabric_ir.h"
#include "cf_vec.h"
#include "cf_names.h"

typedef CF_VEC(char) X64Strings;

/* ELF stores 32-bit offsets. Keep them valid across buffer growth. */
static inline uint32_t x64_string(X64Strings *table, const char *name) {
    size_t n = strlen(name) + 1;
    if (n > UINT32_MAX - table->count) cf_die(0, "ELF string table overflow");
    char *data = cf_vec_reserve(table->data, &table->capacity, table->count + n, 1);
    if (!data) cf_die(0, "cannot allocate ELF string table");
    table->data = data;
    uint32_t off = (uint32_t)table->count;
    memcpy(data + off, name, n);
    table->count += n;
    return off;
}

/* Shared objects and TLS imports are not subject to the executable
 * thunk limit. Keep borrowed names in first-reference order. */
typedef struct {
    CfNames index;
    const char **names;
    size_t capacity;
    uint32_t count;
} X64ElfNames;

static inline uint32_t x64_elf_intern(X64ElfNames *list, const char *name) {
    if (list->count == UINT32_MAX) cf_die(0, "too many ELF imports");
    uint32_t id = cf_names_add(&list->index, 0, name, list->count);
    if (id == list->count) {
        const char **names = cf_vec_reserve(list->names, &list->capacity, id + 1, sizeof(*names));
        if (!names) cf_die(0, "cannot allocate ELF imports");
        list->names = names;
        names[list->count++] = name;
    }
    return id;
}

#endif
