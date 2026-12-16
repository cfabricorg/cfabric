#ifndef CF_OBJECT_H
#define CF_OBJECT_H

#include "cfabric_ir.h"

typedef struct {
    void (*begin)(void *ctx, const GlobalVar *var, bool initialized);
    void (*zeros)(void *ctx, uint32_t count);
    void (*bytes)(void *ctx, const uint8_t *bytes, uint32_t count);
    void (*pointer)(void *ctx, const GlobalInit *init);
    void (*end)(void *ctx, const GlobalVar *var);
    void (*static_bss)(void *ctx, uint32_t size);
} CfObjectGlobals;

bool cf_object_write_globals(void *ctx, const CfObjectGlobals *writer);

enum CfObjectTarget {
    CF_OBJ_CORE, CF_OBJ_GLOBAL, CF_OBJ_STRING, CF_OBJ_EXTERN,
    CF_OBJ_TLS_GLOBAL, CF_OBJ_TLS_EXTERN
};

void cf_object_reset_refs(void);
void cf_object_add_ref(uint32_t offset, enum CfObjectTarget kind, uint32_t target, unsigned reg);
size_t cf_object_ref_count(void);
void cf_object_ref_get(size_t index, uint32_t *offset, enum CfObjectTarget *kind,
                       uint32_t *target, unsigned *reg);
bool cf_object_write_asm(FILE *out, bool macho);

#endif
