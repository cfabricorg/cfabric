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
} CfLinkOutSym;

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
} CfLinkImage;

bool cf_link_write_elf_image(const CfLinkImage *img, const char *out_path,
                             char *err, size_t errcap);

const char *cf_link_s390x_archive_root(const CfLinkModule *mods, uint32_t count,
                                       const char *entry, bool nostdlib);
bool cf_link_s390x(CfLinkModule *mods, uint32_t count, CfLinkOptions *opts,
                   bool zos, bool nostdlib, const char *path, char *err, size_t errcap);

#endif /* CF_LINK_PRIVATE_H */
