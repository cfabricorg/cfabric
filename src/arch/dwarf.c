/* DWARF v4, DWARF32 offsets, target-size code addresses. Each function has
 * its own line sequence and range so a linker can move functions separately. */
#include "dwarf.h"
#include "util.h"
#include <stdlib.h>
#ifdef _WIN32
#include <direct.h>
#define getcwd _getcwd
#else
#include <unistd.h>
#endif

const char *const cf_dwarf_names[DW_SECTIONS] = {
    ".debug_abbrev", ".debug_info", ".debug_line", ".debug_ranges"
};

static void bytes(DwarfSection *s, const void *data, size_t size) {
    if (size > UINT32_MAX - s->size) cf_die(0, "DWARF section overflow");
    if (s->size + size > s->capacity) {
        size_t n = (s->size + size) * 2 + 128;
        s->capacity = n > UINT32_MAX ? UINT32_MAX : (uint32_t)n;
        s->bytes = realloc(s->bytes, s->capacity);
        if (!s->bytes) cf_die(0, "cannot allocate DWARF section");
    }
    memcpy(s->bytes + s->size, data, size);
    s->size += (uint32_t)size;
}

static void string(DwarfSection *s, const char *text) {
    bytes(s, text, strlen(text) + 1);
}

static void byte(DwarfSection *s, uint8_t value) {
    bytes(s, &value, 1);
}

void cf_dwarf_patch(DwarfSection *s, uint32_t offset, uint64_t value, unsigned width) {
    bool be = cf_target_big_endian();
    for (unsigned i = 0; i < width; i++) {
        s->bytes[offset + (be ? width - 1 - i : i)] = (uint8_t)value;
        value >>= 8;
    }
}

static void number(DwarfSection *s, uint64_t value, unsigned width) {
    uint64_t zero = 0;
    bytes(s, &zero, width);
    cf_dwarf_patch(s, s->size - width, value, width);
}

static void uleb(DwarfSection *s, uint32_t value) {
    do {
        uint8_t b = value & 127;
        value >>= 7;
        byte(s, value ? b | 128 : b);
    } while (value);
}

static void sleb(DwarfSection *s, int64_t value) {
    for (;;) {
        uint8_t b = value & 127;
        value >>= 7;
        if (value == ((b & 64) ? -1 : 0)) {
            byte(s, b);
            return;
        }
        byte(s, b | 128);
    }
}

/* Section offsets need relocations on ELF too: the linker concatenates
 * input .debug_line, .debug_abbrev and .debug_ranges contributions. */
static void reference(DwarfSection *s, unsigned target, uint32_t core, uint32_t addend,
                      uint64_t base) {
    if (!(g_cf.cli_flags & CLI_BARE_METAL)) {
        if (s->count == s->ref_capacity) {
            s->ref_capacity = s->count ? 2 * s->count : 16;
            s->refs = realloc(s->refs, s->ref_capacity * sizeof(*s->refs));
            if (!s->refs) cf_die(0, "cannot allocate DWARF relocations");
        }
        s->refs[s->count++] = (DwarfRef){s->size, target, core, addend};
    }
    if (target == DW_TEXT)
        number(s, base + g_cf.cores[core].jit_offset + addend, cf_ptr_size());
    else number(s, 0, 4);
}

static void line_header(DwarfSection *s) {
    /* min instruction size, max ops, is_stmt, line base, line range,
     * opcode base and operand counts for standard opcodes 1..12. */
    static const uint8_t header[] = {
        1, 1, 1, 251, 14, 13, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1
    };
    number(s, 0, 4);
    number(s, 4, 2);
    number(s, 0, 4);
    bytes(s, header, sizeof(header));
    byte(s, 0); /* no include directories, paths relative to comp_dir */
    for (unsigned i = 0; i < CF_DEBUG->file_count; i++) {
        string(s, CF_DEBUG->files[i]);
        byte(s, 0); byte(s, 0); byte(s, 0);
    }
    byte(s, 0);
    cf_dwarf_patch(s, 6, s->size - 10, 4);
}

static void line_row(DwarfSection *s, CfLocation previous, CfLocation loc, uint32_t delta) {
    if (previous.file != loc.file) {
        byte(s, 4); /* DW_LNS_set_file */
        uleb(s, loc.file);
    }
    int64_t advance = (int64_t)loc.line - previous.line;
    if (advance < -5 || advance > 8) {
        byte(s, 3); /* DW_LNS_advance_line */
        sleb(s, advance);
        advance = 0;
    }
    unsigned special = 13 + (unsigned)(advance + 5);
    if (delta > (255 - special) / 14) {
        byte(s, 2); /* DW_LNS_advance_pc */
        uleb(s, delta);
        delta = 0;
    }
    byte(s, (uint8_t)(special + delta * 14));
}

static int code_order(const void *a, const void *b) {
    uint32_t x = g_cf.cores[*(const uint32_t *)a].jit_offset;
    uint32_t y = g_cf.cores[*(const uint32_t *)b].jit_offset;
    return (x > y) - (x < y);
}

void cf_dwarf_build(CfDwarf *dw, uint64_t base) {
    static const uint8_t abbrev[] = {
        1, 0x11, 1,                 /* DW_TAG_compile_unit, children */
        0x25, 8, 3, 8, 0x1b, 8,    /* producer, name, comp_dir: string */
        0x10, 0x17, 0x11, 1, 0x55, 0x17, /* stmt_list, range base, ranges */
        0, 0,
        2, 0x2e, 0,                 /* DW_TAG_subprogram */
        3, 8, 0x3a, 15, 0x3b, 15,  /* name, decl_file, decl_line */
        0x11, 1, 0x12, 6,          /* low_pc: addr, high_pc: data4 (length) */
        0, 0, 0
    };
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) cf_die(0, "cannot resolve DWARF compilation directory");
    *dw = (CfDwarf){0};
    DwarfSection *info = &dw->section[DW_INFO], *line = &dw->section[DW_LINE];
    DwarfSection *ranges = &dw->section[DW_RANGES];
    bytes(&dw->section[DW_ABBREV], abbrev, sizeof(abbrev));
    line_header(line);
    number(info, 0, 4);
    number(info, 4, 2);
    reference(info, DW_ABBREV, 0, 0, 0);
    byte(info, cf_ptr_size());
    byte(info, 1);
    string(info, "CFabric");
    string(info, CF_DEBUG->files[0]);
    string(info, cwd);
    reference(info, DW_LINE, 0, 0, 0);
    number(info, 0, cf_ptr_size()); /* DW_AT_low_pc: absolute ranges */
    reference(info, DW_RANGES, 0, 0, 0);

    uint32_t ids[MAX_CORES], count = 0, row = 0;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (core->is_defined && core->state != CF_CORE_PRUNED && core->jit_offset < g_cf.jit_len)
            ids[count++] = i;
    }
    qsort(ids, count, sizeof(*ids), code_order);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t id = ids[i];
        const IPCore *core = &g_cf.cores[id];
        uint32_t start = core->jit_offset;
        uint32_t end = i + 1 < count ? g_cf.cores[ids[i + 1]].jit_offset : g_cf.jit_len;
        if (end <= start) continue;
        while (row < CF_DEBUG->count && CF_DEBUG->rows[row].offset < start) row++;
        if (row >= CF_DEBUG->count || CF_DEBUG->rows[row].offset >= end) continue;
        CfLocation first = CF_DEBUG->rows[row].loc;
        byte(info, 2);
        string(info, core->name);
        uleb(info, first.file);
        uleb(info, first.line);
        reference(info, DW_TEXT, id, 0, base);
        number(info, end - start, 4);
        reference(ranges, DW_TEXT, id, 0, base);
        reference(ranges, DW_TEXT, id, end - start, base);

        byte(line, 0); byte(line, 1 + cf_ptr_size()); byte(line, 2); /* DW_LNE_set_address */
        reference(line, DW_TEXT, id, 0, base);
        uint32_t pc = start;
        CfLocation prev = {1, 1};
        while (row < CF_DEBUG->count && CF_DEBUG->rows[row].offset < end) {
            CfDebugRow r = CF_DEBUG->rows[row++];
            line_row(line, prev, r.loc, r.offset - pc);
            prev = r.loc;
            pc = r.offset;
        }
        byte(line, 2); uleb(line, end - pc);
        byte(line, 0); byte(line, 1); byte(line, 1); /* DW_LNE_end_sequence */
    }
    if (ranges->size) byte(info, 0); /* end of subprogram list */
    else dw->section[DW_ABBREV].bytes[2] = 0; /* data-only unit, DW_CHILDREN_no */
    number(ranges, 0, cf_ptr_size());
    number(ranges, 0, cf_ptr_size());
    cf_dwarf_patch(info, 0, info->size - 4, 4);
    cf_dwarf_patch(line, 0, line->size - 4, 4);
}

void cf_dwarf_free(CfDwarf *dw) {
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        free(dw->section[i].bytes);
        free(dw->section[i].refs);
    }
    *dw = (CfDwarf){0};
}

void cf_dwarf_init(CfDwarf *dw) {
    *dw = (CfDwarf){0};
}

static uint64_t dwarf_field(const DwarfSection *s, uint32_t offset, unsigned width) {
    bool be = cf_target_big_endian();
    uint64_t value = 0;
    for (unsigned i = 0; i < width; i++) {
        uint8_t b = s->bytes[offset + (be ? width - 1 - i : i)];
        value |= (uint64_t)b << (8 * i);
    }
    return value;
}

static void dwarf_refs(DwarfSection *s, uint32_t offset, unsigned target,
                       uint32_t core, uint32_t addend) {
    if (s->count == s->ref_capacity) {
        s->ref_capacity = s->count ? 2 * s->count : 16;
        s->refs = realloc(s->refs, s->ref_capacity * sizeof(*s->refs));
        if (!s->refs) cf_die(0, "cannot allocate DWARF relocations");
    }
    s->refs[s->count++] = (DwarfRef){offset, target, core, addend};
}

void cf_dwarf_add_text_base(CfDwarf *dw, uint64_t base) {
    if (!base) return;
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        DwarfSection *s = &dw->section[i];
        for (uint32_t j = 0; j < s->count; j++) {
            DwarfRef ref = s->refs[j];
            if (ref.target != DW_TEXT) continue;
            uint64_t value = dwarf_field(s, ref.offset, cf_ptr_size());
            cf_dwarf_patch(s, ref.offset, value + base, cf_ptr_size());
        }
    }
}

void cf_dwarf_merge(CfDwarf *acc, CfDwarf *unit) {
    uint32_t offsets[DW_SECTIONS];
    for (unsigned i = 0; i < DW_SECTIONS; i++) offsets[i] = acc->section[i].size;
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        DwarfSection *src = &unit->section[i];
        for (uint32_t j = 0; j < src->count; j++) {
            DwarfRef *ref = &src->refs[j];
            if (ref->target != DW_TEXT)
                cf_dwarf_patch(src, ref->offset, offsets[ref->target] + ref->addend, 4);
        }
    }
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        DwarfSection *src = &unit->section[i];
        DwarfSection *dst = &acc->section[i];
        uint32_t base = offsets[i];
        bytes(dst, src->bytes, src->size);
        for (uint32_t j = 0; j < src->count; j++) {
            DwarfRef ref = src->refs[j];
            ref.offset += base;
            dwarf_refs(dst, ref.offset, ref.target, ref.core, ref.addend);
        }
    }
    cf_dwarf_free(unit);
}

/* Bare-metal ELF writers produce load segments without a section table.
 * Describe the existing code, then append non-allocated sections outside
 * the load segments. A separate file only needs the address of .text. */
static void image_section(DwarfSection *table, unsigned width, uint32_t name,
                          unsigned type, unsigned flags, uint32_t address,
                          uint32_t offset, uint32_t size) {
    number(table, name, 4);
    number(table, type, 4);
    number(table, flags, width);
    number(table, address, width);
    number(table, offset, width);
    number(table, size, width);
    number(table, 0, 4); /* link */
    number(table, 0, 4); /* info */
    number(table, 1, width);
    number(table, 0, width);
}

void cf_dwarf_image(const char *image, const char *companion) {
    uint8_t header[64] = {0x7f, 'E', 'L', 'F', 2, 1, 1};
    DwarfSection eh = {.bytes = header}, table = {0}, names = {0};
    FILE *out;
    if (g_cf.target_arch == ARCH_ARM64) {
        /* The arm64 boot image is raw. Its companion is an ELF64 file. */
        CF_DEBUG->image_base = 0x40080000;
        cf_dwarf_patch(&eh, 16, 2, 2);    /* ET_EXEC */
        cf_dwarf_patch(&eh, 18, 183, 2);  /* EM_AARCH64 */
        cf_dwarf_patch(&eh, 20, 1, 4);
        cf_dwarf_patch(&eh, 24, CF_DEBUG->image_base, 8);
        cf_dwarf_patch(&eh, 52, sizeof(header), 2);
        out = NULL;
    } else {
        out = fopen(image, companion ? "rb" : "rb+");
        if (!out || fread(header, 1, sizeof(header), out) != sizeof(header) ||
            memcmp(header, "\177ELF", 4) || (header[4] != 1 && header[4] != 2))
            cf_die(0, "cannot read bare-metal ELF header");
    }

    unsigned width = header[4] == 2 ? 8 : 4;
    unsigned ehsize = width == 8 ? 64 : 52, shsize = width == 8 ? 64 : 40;
    if (companion) {
        if (out) fclose(out);
        out = fopen(companion, "wb");
        cf_dwarf_patch(&eh, 24 + width, 0, width); /* no program headers */
        cf_dwarf_patch(&eh, ehsize - 10, 0, 4);
    }
    if (!out || fseek(out, companion ? (long)ehsize : 0L, companion ? SEEK_SET : SEEK_END))
        cf_die(0, "cannot position bare-metal debug output");

    CfDwarf dw;
    cf_dwarf_build(&dw, CF_DEBUG->image_base);
    uint8_t zero[64] = {0};
    bytes(&table, zero, shsize);
    byte(&names, 0);
    image_section(&table, width, names.size, companion ? 8 : 1, 6, CF_DEBUG->image_base,
                  companion ? 0 : CF_DEBUG->image_offset, g_cf.jit_len);
    string(&names, ".text");
    for (unsigned i = 0; i <= DW_SECTIONS; i++) {
        uint32_t name = names.size;
        string(&names, i == DW_SECTIONS ? ".shstrtab" : cf_dwarf_names[i]);
        DwarfSection *s = i == DW_SECTIONS ? &names : &dw.section[i];
        image_section(&table, width, name, i == DW_SECTIONS ? 3 : 1, 0, 0, ftell(out), s->size);
        if (fwrite(s->bytes, 1, s->size, out) != s->size) cf_die(0, "cannot write ELF debug section");
    }
    cf_write_zeros(out, (width - (unsigned)ftell(out) % width) % width);
    cf_dwarf_patch(&eh, 24 + 2 * width, ftell(out), width);
    cf_dwarf_patch(&eh, ehsize - 6, shsize, 2);
    cf_dwarf_patch(&eh, ehsize - 4, DW_SECTIONS + 3, 2);
    cf_dwarf_patch(&eh, ehsize - 2, DW_SECTIONS + 2, 2);
    if (fwrite(table.bytes, 1, table.size, out) != table.size || fseek(out, 0, SEEK_SET) ||
        fwrite(header, 1, ehsize, out) != ehsize || fclose(out))
        cf_die(0, "cannot write ELF debug headers");
    free(names.bytes);
    free(table.bytes);
    cf_dwarf_free(&dw);
}

/* --- ELF linked-image DWARF section tables ------------------------------- */

static void elf_put(uint8_t *p, uint64_t v, unsigned width, bool be) {
    for (unsigned i = 0; i < width; i++) {
        p[be ? width - 1 - i : i] = (uint8_t)(v >> (8 * i));
    }
}

static size_t dwarf_align(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

static void elf_shdr(uint8_t *p, const CfElfSectionInfo *s, uint32_t name,
                     bool is64, bool be) {
    unsigned w = is64 ? 8 : 4;
    memset(p, 0, is64 ? 64 : 40);
    elf_put(p, name, 4, be);
    elf_put(p + 4, s->type, 4, be);
    elf_put(p + 8, s->flags, w, be);
    elf_put(p + 8 + w, s->addr, w, be);
    elf_put(p + 8 + 2 * w, s->offset, w, be);
    elf_put(p + 8 + 3 * w, s->size, w, be);
    elf_put(p + 8 + 4 * w, s->link, 4, be);
    elf_put(p + 12 + 4 * w, s->info, 4, be);
    elf_put(p + 16 + 4 * w, s->addralign, w, be);
    elf_put(p + 16 + 5 * w, s->entsize, w, be);
}

void cf_dwarf_elf_append(const CfDwarf *dw, uint8_t **file, size_t *file_size,
                         const CfElfSectionInfo *base, unsigned nbase, bool is64,
                         bool big_endian, uint64_t *shoff, uint16_t *shnum,
                         uint16_t *shstrndx) {
    unsigned ndebug = dw ? DW_SECTIONS : 0;
    unsigned ntotal = nbase + ndebug + 1; /* NULL/base + debug + shstrtab */
    CfElfSectionInfo *sec = calloc(ntotal, sizeof(*sec));
    uint32_t *nameoff = calloc(ntotal, sizeof(*nameoff));
    if (!sec || !nameoff) cf_die(0, "cannot allocate ELF section table");
    for (unsigned i = 0; i < nbase; i++) sec[i] = base[i];
    size_t cur = dwarf_align(*file_size, 8);
    for (unsigned i = 0; i < ndebug; i++) {
        CfElfSectionInfo *s = &sec[nbase + i];
        s->name = cf_dwarf_names[i];
        s->type = 1; /* SHT_PROGBITS */
        s->offset = cur;
        s->size = dw->section[i].size;
        s->addralign = 1;
        cur += s->size;
    }
    unsigned shstr_idx = nbase + ndebug;
    sec[shstr_idx].name = ".shstrtab";
    sec[shstr_idx].type = 3; /* SHT_STRTAB */
    sec[shstr_idx].offset = cur;
    sec[shstr_idx].addralign = 1;
    size_t strsz = 1;
    for (unsigned i = 0; i < ntotal; i++)
        if (sec[i].name) strsz += strlen(sec[i].name) + 1;
    sec[shstr_idx].size = strsz;
    unsigned shsize = is64 ? 64 : 40;
    uint64_t table_off = dwarf_align(cur + strsz, 8);
    size_t total = (size_t)table_off + (size_t)ntotal * shsize;
    uint8_t *grown = realloc(*file, total);
    if (!grown) cf_die(0, "cannot allocate ELF debug image");
    if (total > *file_size) memset(grown + *file_size, 0, total - *file_size);
    *file = grown;
    /* Populate section bytes and the section-name string table. */
    uint8_t *strtab = calloc(1, strsz);
    if (!strtab) cf_die(0, "cannot allocate ELF section names");
    uint32_t off = 1;
    for (unsigned i = 0; i < ntotal; i++) {
        if (!sec[i].name) continue;
        nameoff[i] = off;
        size_t n = strlen(sec[i].name) + 1;
        memcpy(strtab + off, sec[i].name, n);
        off += (uint32_t)n;
    }
    for (unsigned i = 0; i < ndebug; i++)
        if (dw->section[i].size)
            memcpy(grown + sec[nbase + i].offset, dw->section[i].bytes,
                   dw->section[i].size);
    memcpy(grown + sec[shstr_idx].offset, strtab, strsz);
    free(strtab);
    for (unsigned i = 0; i < ntotal; i++)
        elf_shdr(grown + table_off + (size_t)i * shsize, &sec[i], nameoff[i],
                 is64, big_endian);
    *shoff = table_off;
    *shnum = (uint16_t)ntotal;
    *shstrndx = (uint16_t)shstr_idx;
    *file_size = total;
    free(sec);
    free(nameoff);
}

int cf_dwarf_elf_companion(const char *path, const CfDwarf *dw, bool is64,
                           bool big_endian, uint16_t machine, uint32_t etype,
                           uint64_t text_addr, uint64_t text_size) {
    unsigned ehsize = is64 ? 64 : 52;
    uint8_t *file = calloc(1, ehsize);
    if (!file) cf_die(0, "cannot allocate ELF debug companion");
    size_t size = ehsize;
    /* addr2line looks up PCs in allocated sections. SHT_NOBITS describes
     * the executable's address range without duplicating its code. */
    CfElfSectionInfo base[] = {
        {0},
        {".text", 8, 6, text_addr, 0, text_size, 16, 0, 0, 0},
    };
    uint64_t shoff = 0;
    uint16_t shnum = 0, shstrndx = 0;
    cf_dwarf_elf_append(dw, &file, &size, base, 2, is64, big_endian,
                        &shoff, &shnum, &shstrndx);
    static const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0};
    memcpy(file, ident, 7);
    file[4] = is64 ? 2 : 1;
    file[5] = big_endian ? 2 : 1;
    elf_put(file + 16, etype, 2, big_endian);
    elf_put(file + 18, machine, 2, big_endian);
    elf_put(file + 20, 1, 4, big_endian);
    if (is64) {
        elf_put(file + 24, 0, 8, big_endian);
        elf_put(file + 32, 0, 8, big_endian);
        elf_put(file + 40, shoff, 8, big_endian);
        elf_put(file + 48, 0, 4, big_endian);
        elf_put(file + 52, ehsize, 2, big_endian);
        elf_put(file + 54, 56, 2, big_endian);
        elf_put(file + 56, 0, 2, big_endian);
        elf_put(file + 58, 64, 2, big_endian);
        elf_put(file + 60, shnum, 2, big_endian);
        elf_put(file + 62, shstrndx, 2, big_endian);
    } else {
        elf_put(file + 24, 0, 4, big_endian);
        elf_put(file + 28, 0, 4, big_endian);
        elf_put(file + 32, shoff, 4, big_endian);
        elf_put(file + 36, 0, 4, big_endian);
        elf_put(file + 40, ehsize, 2, big_endian);
        elf_put(file + 42, 32, 2, big_endian);
        elf_put(file + 44, 0, 2, big_endian);
        elf_put(file + 46, 40, 2, big_endian);
        elf_put(file + 48, shnum, 2, big_endian);
        elf_put(file + 50, shstrndx, 2, big_endian);
    }
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, size, out) == size && fclose(out) == 0;
    free(file);
    if (!ok) {
        fprintf(stderr, "cfabric: cannot write '%s'\n", path);
        return 1;
    }
    return 0;
}
