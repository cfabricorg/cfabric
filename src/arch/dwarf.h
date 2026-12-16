#ifndef CF_DWARF_H
#define CF_DWARF_H

#include "cfabric_ir.h"

enum { DW_ABBREV, DW_INFO, DW_LINE, DW_RANGES, DW_SECTIONS, DW_TEXT };
typedef struct {
    uint32_t offset, target, core, addend;
} DwarfRef;
typedef struct {
    uint8_t *bytes;
    uint32_t size, capacity;
    DwarfRef *refs;
    uint32_t count, ref_capacity;
} DwarfSection;
typedef struct {
    DwarfSection section[DW_SECTIONS];
} CfDwarf;

extern const char *const cf_dwarf_names[DW_SECTIONS];
void cf_dwarf_build(CfDwarf *dw, uint64_t base);
void cf_dwarf_image(const char *image, const char *companion);
void cf_dwarf_free(CfDwarf *dw);
void cf_dwarf_patch(DwarfSection *s, uint32_t offset, uint64_t value, unsigned width);

#endif
