#ifndef CF_DWARF_H
#define CF_DWARF_H

#include "cfabric_ir.h"
#include <stddef.h>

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
typedef struct CfDwarf {
    DwarfSection section[DW_SECTIONS];
} CfDwarf;

extern const char *const cf_dwarf_names[DW_SECTIONS];
void cf_dwarf_build(CfDwarf *dw, uint64_t base);
void cf_dwarf_image(const char *image, const char *companion);
void cf_dwarf_free(CfDwarf *dw);
void cf_dwarf_patch(DwarfSection *s, uint32_t offset, uint64_t value, unsigned width);
/* Linked images: concatenate per-TU debug sections, relocating section offsets
 * into the combined sections, and translate text-section-relative addresses to
 * the final virtual address of .text. */
void cf_dwarf_merge(CfDwarf *acc, CfDwarf *unit);
void cf_dwarf_add_text_base(CfDwarf *dw, uint64_t base);
void cf_dwarf_init(CfDwarf *dw);
typedef struct {
    const char *name;
    uint32_t type;
    uint64_t flags, addr, offset, size, addralign, entsize;
    uint32_t link, info;
} CfElfSectionInfo;
void cf_dwarf_elf_append(const CfDwarf *dw, uint8_t **file, size_t *file_size,
                         const CfElfSectionInfo *base, unsigned nbase, bool is64,
                         bool big_endian, uint64_t *shoff, uint16_t *shnum,
                         uint16_t *shstrndx);
int cf_dwarf_elf_companion(const char *path, const CfDwarf *dw, bool is64,
                           bool big_endian, uint16_t machine, uint32_t etype,
                           uint64_t text_addr, uint64_t text_size);

#endif
