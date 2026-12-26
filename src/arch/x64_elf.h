#ifndef CF_X64_ELF_H
#define CF_X64_ELF_H

#include "cfabric_ir.h"
#include "cf_vec.h"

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

#endif
