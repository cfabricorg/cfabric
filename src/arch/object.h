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
    CF_OBJ_TLS_GLOBAL, CF_OBJ_TLS_EXTERN,
    CF_OBJ_TLSGD_GLOBAL, CF_OBJ_TLSGD_EXTERN,
    CF_OBJ_TLSDESC_GLOBAL, CF_OBJ_TLSDESC_EXTERN,
    CF_OBJ_CORE_ABS64, CF_OBJ_GLOBAL_ABS64, CF_OBJ_EXTERN_ABS64,
    /* Standalone-assembly label references: the recorded offset is the
     * placeholder field itself (unlike lea-style refs, which point at
     * the instruction start). */
    CF_OBJ_PLT_EXTERN, CF_OBJ_PC32_EXTERN, CF_OBJ_ABS32_EXTERN
};

uint32_t cf_elf32_tls_resolver(void);
void cf_object_reset_refs(void);
void cf_object_add_ref(uint32_t offset, enum CfObjectTarget kind, uint32_t target, unsigned reg);
void cf_object_add_ref_ex(uint32_t offset, enum CfObjectTarget kind, uint32_t target,
                          unsigned reg, int64_t addend);
size_t cf_object_ref_count(void);
void cf_object_ref_get(size_t index, uint32_t *offset, enum CfObjectTarget *kind,
                       uint32_t *target, unsigned *reg);
void cf_object_ref_get_ex(size_t index, uint32_t *offset, enum CfObjectTarget *kind,
                          uint32_t *target, unsigned *reg, int64_t *addend);
bool cf_arm64_stage_macho_executable(const char *path, const char *identifier, char *stage);
bool cf_object_write_asm(FILE *out, bool macho);

enum CfObjectSectionClass {
    CF_OSEC_SKIP = 0,
    CF_OSEC_TEXT = 1,
    CF_OSEC_RO = 2,
    CF_OSEC_DATA = 3,
    CF_OSEC_BSS = 4,
    CF_OSEC_TLS = 5
};
int cf_object_section_class(const char *name, uint32_t type, uint64_t flags);
typedef bool (*CfObjectFileLoader)(void *ctx, const char *path);
bool cf_object_load_archive(void *ctx, CfObjectFileLoader loader, const char *path);

#endif
