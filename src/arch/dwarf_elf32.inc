/* Shared by the ELF32 object writers. Their per-function text sections
 * already have symbols. Reserve only the debug section symbols before
 * the first global so sh_info and existing relocation indexes stay valid. */
#include "dwarf.h"

typedef struct {
    CfDwarf dw;
    uint16_t first;
    uint32_t symbols[DW_SECTIONS], names[DW_SECTIONS], relnames[DW_SECTIONS];
    Buf data;
} Debug32;

/* The same translation unit can be serialized twice with --debug-file.
 * Retain capacity, never the companion's section contents or symbols. */
static void dwarf32_prepare_writer(void) {
    s_sym_count = s_grec_count = s_drel_count = s_data_rel_count = 0;
    s_strtab.len = s_data.len = s_bss_len = 0;
    free(s_core_sym);
    free(s_global_sym);
    free(s_extern_sym);
}

static bool dwarf32_rela(void) {
    return g_cf.target_arch == ARCH_PPC32 || g_cf.target_arch == ARCH_RV32;
}

static Debug32 *dwarf32_begin(Buf *strings, uint16_t *next) {
    Debug32 *d = calloc(1, sizeof(*d));
    if (!d) cf_die(0, "cannot allocate ELF32 debug sections");
    cf_dwarf_build(&d->dw, 0);
    d->first = *next;
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        d->names[i] = str_intern(strings, cf_dwarf_names[i]);
        d->symbols[i] = sym_add(0, (*next)++, 0, 0, STB_LOCAL_, STT_SECTION_, 0);
    }
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        if (!d->dw.section[i].count) continue;
        char name[32];
        snprintf(name, sizeof(name), "%s%s", dwarf32_rela() ? ".rela" : ".rel", cf_dwarf_names[i]);
        d->relnames[i] = str_intern(strings, name);
        (*next)++;
    }
    return d;
}

static uint32_t dwarf32_layout(Debug32 *d, Elf32Shdr *sh, uint32_t symtab, uint32_t offset) {
    unsigned rel = d->first + DW_SECTIONS;
    bool rela = dwarf32_rela();
    uint32_t type = g_cf.target_arch == ARCH_ARM32 || g_cf.target_arch == ARCH_MIPS32 ? 2 : 1;
    Buf *buf = &d->data;
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        DwarfSection *s = &d->dw.section[i];
        if (s->count) {
            uint32_t stride = rela ? 12 : 8;
            sh[rel++] = (Elf32Shdr){d->relnames[i], rela ? 4u : 9u, 0, 0, offset + buf->len,
                stride * s->count, symtab, d->first + i, 4, stride};
            for (unsigned j = 0; j < s->count; j++) {
                DwarfRef r = s->refs[j];
                uint32_t symbol = r.target == DW_TEXT ? (uint32_t)core_symbol(r.core) : d->symbols[r.target];
                if (symbol > 0xffffff) cf_die(0, "invalid ELF32 debug relocation");
                uint32_t values[] = {r.offset, (symbol << 8) | type, r.addend};
                if (cf_target_big_endian())
                    for (int k = 0; k < 3; k++) values[k] = __builtin_bswap32(values[k]);
                buf_bytes(buf, values, stride);
                cf_dwarf_patch(s, r.offset, rela ? 0 : r.addend, 4);
            }
        }
        sh[d->first + i] = (Elf32Shdr){d->names[i], SHT_PROGBITS, 0, 0, offset + buf->len,
                                       s->size, 0, 0, 1, 0};
        buf_bytes(buf, s->bytes, s->size);
        buf_pad(buf, 4);
    }
    return offset + buf->len;
}

static void dwarf32_write(Debug32 *d, FILE *out) {
    fwrite(d->data.p, 1, d->data.len, out);
    cf_dwarf_free(&d->dw);
    free(d->data.p);
    free(d);
}
