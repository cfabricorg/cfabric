/* Internal interface between the link driver and the ELF image writer. */
#ifndef CF_LINK_PRIVATE_H
#define CF_LINK_PRIVATE_H

#include "link.h"

#define CF_LINK_EM_S390 22u
#define CF_LINK_OSABI_STANDALONE 255u

static inline void link_store(uint8_t *p, uint64_t value, unsigned size, bool be) {
    for (unsigned i = 0; i < size; i++) {
        p[be ? size - 1 - i : i] = (uint8_t)value;
        value >>= 8;
    }
}

typedef struct {
    const char *name;
    uint64_t    addr;
    uint64_t    size;
    uint8_t     bind;
    uint8_t     type;
    uint8_t     visibility;
    bool        absolute;
} CfLinkOutSym;

typedef struct CfLinkImports {
    struct CfLinkImport *head;
    CfLinkReloc *relocs;
    uint32_t nsym, nrel, capacity;
    bool textrel;
} CfLinkImports;

/* ELF64 import tables, in order within a single loadable segment. */
typedef struct {
    uint8_t *bytes;
    uint64_t addr, str, hash, rela, dynamic, end;
} CfLinkDynamic;

uint8_t *cf_link_read_bytes(const char *path, size_t *size, char *err, size_t errcap);
bool cf_link_read_side_deck(CfLinkImports *imports, const char *path, char *err, size_t errcap);
bool cf_link_write_side_deck(const char *dll, const CfLinkSymbol *const *symbols, uint32_t count,
                             const char *path, char *err, size_t errcap);
void cf_link_free_imports(CfLinkImports *imports);
bool cf_link_has_import(const CfLinkImports *in, const char *name);
bool cf_link_import_reloc(CfLinkImports *imports, const CfLinkSymbol *sym, const CfLinkReloc *r,
                          uint64_t addr, bool text, char *err, size_t errcap);
bool cf_link_build_dynamic(const CfLinkImports *imports, CfLinkDynamic *out);

typedef struct {
    const CfLinkTarget *target;
    uint8_t             osabi;
    uint32_t            flags;
    uint64_t            entry;
    uint64_t            text_addr;
    const uint8_t      *text;
    uint64_t            text_size;
    uint64_t            data_addr;
    const uint8_t      *data;
    uint64_t            data_file_size;
    uint64_t            bss_addr;
    uint64_t            bss_size;
    const CfLinkOutSym *syms;
    uint32_t            nsyms;
    const CfLinkImports *imports;
} CfLinkImage;

bool cf_link_write_elf_image(const CfLinkImage *img, const char *out_path,
                             char *err, size_t errcap);

const char *cf_link_s390x_archive_root(const CfLinkModule *mods, uint32_t count,
                                       const char *entry, bool nostdlib);
bool cf_link_s390x(CfLinkModule *mods, uint32_t count, CfLinkOptions *opts,
                   bool zos, bool nostdlib, const char *path, char *err, size_t errcap);

#endif /* CF_LINK_PRIVATE_H */
