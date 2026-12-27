/* Native ARM64 Mach-O serialization. The section contents and fixups are
 * already available from the emitter, so only the system linker is needed. */
#if defined(__APPLE__) && !defined(__CFABRIC__)
#include <mach-o/arm64/reloc.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach-o/reloc.h>
#include <mach/vm_prot.h>
#else
#include "cf_macho.h"
#ifndef ARM_ASM_STRING_SPAN
#define ARM_ASM_STRING_SPAN (1u << 23)
#endif
#endif

enum {
    M_TEXT, M_CONST, M_DATA, M_TLV, M_TLS, M_BSS, M_SECTION_COUNT
};

typedef struct {
    struct section_64 header;
    uint8_t *contents;
    size_t contents_cap;
    struct relocation_info *relocs;
    size_t reloc_cap;
} MachSection;

typedef struct {
    MachSection sections[M_SECTION_COUNT + DW_SECTIONS + 1];
    MachSection *current;
    struct nlist_64 *symbols;
    uint32_t *symbol_index;
    uint32_t symbol_count;
    uint32_t symbol_cap;
    uint32_t index_cap;
    char *strings;
    size_t strings_cap;
    uint32_t strings_size;
} MachObject;

static void macho_symbol_rehash(MachObject *obj, uint32_t new_cap) {
    uint32_t *next = calloc(new_cap, sizeof(*next));
    if (!next) cf_die(0, "cannot allocate Mach-O symbol index");
    for (uint32_t id = 0; id < obj->symbol_count; id++) {
        const char *key = obj->strings + obj->symbols[id].n_un.n_strx;
        uint32_t hash = 2166136261u;
        for (size_t i = 0; key[i]; i++) hash = (hash ^ (uint8_t)key[i]) * 16777619u;
        uint32_t slot = hash & (new_cap - 1);
        while (next[slot]) slot = (slot + 1) & (new_cap - 1);
        next[slot] = id + 1;
    }
    free(obj->symbol_index);
    obj->symbol_index = next;
    obj->index_cap = new_cap;
}

static uint32_t macho_symbol(MachObject *obj, const char *prefix, const char *name) {
    if ((size_t)(obj->symbol_count + 1) * 2 >= obj->index_cap)
        macho_symbol_rehash(obj, obj->index_cap * 2);
    if (obj->symbol_count >= obj->symbol_cap) {
        uint32_t next_cap = obj->symbol_cap ? obj->symbol_cap * 2 : 64;
        struct nlist_64 *next = realloc(obj->symbols,
                                        (size_t)next_cap * sizeof(*next));
        if (!next) cf_die(0, "cannot grow Mach-O symbol table");
        obj->symbols = next;
        obj->symbol_cap = next_cap;
    }
    size_t prefix_len = strlen(prefix), name_len = strlen(name);
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < prefix_len; i++) hash = (hash ^ (uint8_t)prefix[i]) * 16777619u;
    for (size_t i = 0; i < name_len; i++) hash = (hash ^ (uint8_t)name[i]) * 16777619u;
    uint32_t slot = hash & (obj->index_cap - 1);
    while (obj->symbol_index[slot]) {
        uint32_t id = obj->symbol_index[slot] - 1;
        const char *key = obj->strings + obj->symbols[id].n_un.n_strx;
        if (!strncmp(key, prefix, prefix_len) && !strcmp(key + prefix_len, name)) return id;
        slot = (slot + 1) & (obj->index_cap - 1);
    }
    uint32_t offset = obj->strings_size;
    obj->strings_size += prefix_len + name_len + 1;
    obj->strings = object_reserve(obj->strings, &obj->strings_cap, obj->strings_size, 1);
    memcpy(obj->strings + offset, prefix, prefix_len);
    memcpy(obj->strings + offset + prefix_len, name, name_len + 1);
    uint32_t id = obj->symbol_count++;
    obj->symbol_index[slot] = id + 1;
    obj->symbols[id] = (struct nlist_64){ .n_un.n_strx = offset, .n_type = N_UNDF | N_EXT };
    return id;
}

static void macho_define(MachObject *obj, const char *prefix, const char *name, unsigned section,
                         uint32_t offset, bool external, bool weak, uint8_t visibility) {
    struct nlist_64 *sym = &obj->symbols[macho_symbol(obj, prefix, name)];
    /* A raw assembler label can collide with a definition. Keep the same
     * type bits when an undefined reference later names this symbol. */
    sym->n_type = N_SECT | (external ? N_EXT : 0);
    if (external && (visibility == VIS_HIDDEN || visibility == VIS_INTERNAL)) sym->n_type |= N_PEXT;
    sym->n_sect = section + 1;
    sym->n_desc = external && weak ? N_WEAK_DEF : 0;
    sym->n_value = offset;
}

static uint32_t macho_reference(MachObject *obj, ArmSymbolRef target) {
    uint32_t id = macho_symbol(obj, target.prefix, target.name);
    struct nlist_64 *sym = &obj->symbols[id];
    if (target.external) {
        const ExternFn *external = target.external;
        if (external->visibility == VIS_HIDDEN || external->visibility == VIS_INTERNAL)
            sym->n_type |= N_PEXT | N_EXT;
        if (!sym->n_sect && external->weak_undefined)
            sym->n_desc |= N_WEAK_REF;
    }
    return id;
}

/* A section base plus a byte offset is not stable once the linker may split
 * the section into per-symbol atoms (MH_SUBSECTIONS_VIA_SYMBOLS, which ld64
 * also needs in order to coalesce weak definitions).  Materialize a local
 * symbol at the exact offset and reference that instead, so labels, static
 * function addresses and data-pool entries survive atom reordering. */
static void macho_resolve_point(MachObject *obj, ArmSymbolRef *target, char *name, size_t cap) {
    if (target->external) return;
    unsigned section;
    if (!strcmp(target->name, ARM_ASM_CODE)) section = M_TEXT;
    else if (!strcmp(target->name, ARM_ASM_DATA)) section = M_DATA;
    else return;
    snprintf(name, cap, "%s_%u", target->name, (unsigned)target->addend);
    macho_define(obj, "", name, section, (uint32_t)target->addend, false, false, VIS_DEFAULT);
    if (section == M_TEXT && (g_cf.cli_flags & CLI_GC_FUNCTIONS) && target->addend)
        obj->symbols[macho_symbol(obj, "", name)].n_desc |= N_ALT_ENTRY;
    target->name = name;
    target->addend = 0;
}

static void macho_reloc(MachSection *section, uint32_t offset, uint32_t symbol,
                       unsigned type, unsigned length, bool pcrel) {
    uint32_t i = section->header.nreloc++;
    section->relocs = object_reserve(section->relocs, &section->reloc_cap, i + 1, sizeof(*section->relocs));
    section->relocs[i] = (struct relocation_info){
        .r_address = offset, .r_symbolnum = symbol, .r_pcrel = pcrel, .r_length = length,
        .r_extern = type != ARM64_RELOC_ADDEND, .r_type = type,
    };
}

static void macho_address_reloc(MachSection *section, uint32_t offset, uint32_t symbol,
                               uint32_t addend, unsigned type, bool pcrel) {
    macho_reloc(section, offset, symbol, type, 2, pcrel);
    /* Relocs are written in reverse order; each ADDEND precedes its fixup. */
    if (addend) macho_reloc(section, offset, addend, ARM64_RELOC_ADDEND, 2, false);
}

static void macho_code_relocs(MachObject *obj) {
    MachSection *text = &obj->sections[M_TEXT];
    for (uint32_t i = 0; i < s_reloc_count; i++) {
        const ArmReloc *reloc = &s_relocs[i];
        char local[32];
        bool got;
        ArmSymbolRef target = arm_reloc_symbol(reloc, local, &got);
        char point[48];
        macho_resolve_point(obj, &target, point, sizeof(point));
        uint32_t symbol = macho_reference(obj, target), off = reloc->offset;
        if (reloc->kind == RELOC_CALL || reloc->kind == RELOC_CALL_EXTERN || reloc->kind == RELOC_TAIL) {
            macho_reloc(text, off, symbol, ARM64_RELOC_BRANCH26, 2, true);
            continue;
        }
        if (reloc->kind == RELOC_TLSDESC || reloc->kind == RELOC_EXTERN_TLSDESC) {
            macho_address_reloc(text, off, symbol, (uint32_t)target.addend,
                                CF_ARM64_RELOC_TLSDESC, true);
            macho_address_reloc(text, off + 4, symbol, (uint32_t)target.addend,
                                CF_ARM64_RELOC_TLSDESC, false);
            macho_address_reloc(text, off + 8, symbol, (uint32_t)target.addend,
                                CF_ARM64_RELOC_TLSDESC, false);
            continue;
        }
        bool tls = reloc->kind == RELOC_TLS || reloc->kind == RELOC_EXTERN_TLS;
        bool tlsgd = reloc->kind == RELOC_TLSGD || reloc->kind == RELOC_EXTERN_TLSGD;
        if (tls && cf_target_windows()) {
            macho_reloc(text, off, symbol, CF_ARM64_RELOC_PE_TLS_OFFSET, 3, false);
            continue;
        }
        bool elf_tls = tls && arm64_elf_tls_target();
        if ((got || tls) && !tlsgd) {
            uint32_t rd = reloc->reg;
            uint32_t load = 0xF9400000u | (rd << 5) | rd;
            memcpy(text->contents + off + 4, &load, sizeof(load));
        }
        macho_address_reloc(text, off, symbol, (uint32_t)target.addend,
                            tlsgd ? CF_ARM64_RELOC_TLSGD_PAGE21 :
                            elf_tls ? CF_ARM64_RELOC_TLSIE_PAGE21 :
                            tls ? ARM64_RELOC_TLVP_LOAD_PAGE21 :
                            got ? ARM64_RELOC_GOT_LOAD_PAGE21 : ARM64_RELOC_PAGE21, true);
        macho_address_reloc(text, off + 4, symbol, (uint32_t)target.addend,
                            tlsgd ? CF_ARM64_RELOC_TLSGD_PAGEOFF12 :
                            elf_tls ? CF_ARM64_RELOC_TLSIE_PAGEOFF12 :
                            tls ? ARM64_RELOC_TLVP_LOAD_PAGEOFF12 :
                            got ? ARM64_RELOC_GOT_LOAD_PAGEOFF12 : ARM64_RELOC_PAGEOFF12, false);
    }
}

static void macho_append(MachSection *section, const void *bytes, uint32_t count) {
    uint32_t offset = (uint32_t)section->header.size;
    section->header.size += count;
    if (section->header.flags == S_ZEROFILL || count == 0) return;
    section->contents = object_reserve(section->contents, &section->contents_cap, section->header.size, 1);
    uint8_t *dst = section->contents + offset;
    if (bytes) memcpy(dst, bytes, count);
    else memset(dst, 0, count);
}

static void macho_align(MachSection *section, uint32_t alignment) {
    uint32_t power = 0;
    while ((1u << power) < alignment) power++;
    if (power > section->header.align) section->header.align = power;
    macho_append(section, NULL, (0u - (uint32_t)section->header.size) & (alignment - 1));
}

static void macho_pointer(MachSection *section, uint32_t symbol, uint64_t addend) {
    macho_reloc(section, (uint32_t)section->header.size, symbol, ARM64_RELOC_UNSIGNED, 3, false);
    macho_append(section, &addend, sizeof(addend));
}

static void macho_global_begin(void *ctx, const GlobalVar *var, bool initialized) {
    MachObject *obj = ctx;
    unsigned id = (unsigned)(var - g_cf.globals);
    char local[32];
    char initname[CF_IDENT_SIZE + 32];
    const char *prefix;
    const char *name = object_global_name(id, local, &prefix);
    unsigned section = initialized ? M_DATA : M_BSS;
    if (var->thread_local) {
        if (cf_target_windows()) {
            /* Record a section-relative symbol for PE TLS fixups. */
            MachSection *td = &obj->sections[M_TLS];
            macho_align(td, var->alignment ? (unsigned)var->alignment : cf_type_align(var->type));
            if ((uint32_t)td->header.size < var->data_off)
                macho_append(td, NULL, var->data_off - (uint32_t)td->header.size);
            obj->current = td;
            bool external = !var->is_static;
            macho_define(obj, prefix, name, M_TLS, (uint32_t)td->header.size,
                         external, external && var->weak, external ? var->visibility : VIS_DEFAULT);
            return;
        }
        if (arm64_elf_tls_target()) {
            /* ELF uses real .tdata/.tbss sections (internally M_TLS/M_TLV). */
            section = initialized ? M_TLS : M_TLV;
            obj->current = &obj->sections[section];
            macho_align(obj->current, var->alignment ? (unsigned)var->alignment : cf_type_align(var->type));
            bool external = !var->is_static;
            macho_define(obj, prefix, name, section, (uint32_t)obj->current->header.size,
                         external, external && var->weak, external ? var->visibility : VIS_DEFAULT);
            return;
        }
        MachSection *tlv = &obj->sections[M_TLV];
        macho_align(tlv, 8);
        macho_define(obj, prefix, name, M_TLV, (uint32_t)tlv->header.size,
                     !var->is_static, var->weak, var->visibility);
        macho_pointer(tlv, macho_symbol(obj, "", "__tlv_bootstrap"), 0);
        macho_append(tlv, NULL, 8);
        snprintf(initname, sizeof(initname), "%s%s$tlv$init", prefix, name);
        macho_pointer(tlv, macho_symbol(obj, "", initname), 0);
        section = M_TLS;
        name = initname;
        prefix = "";
    }
    obj->current = &obj->sections[section];
    macho_align(obj->current, var->alignment ? (unsigned)var->alignment : cf_type_align(var->type));
    bool external = !var->thread_local && !var->is_static;
    macho_define(obj, prefix, name, section, (uint32_t)obj->current->header.size,
                 external, external && var->weak, external ? var->visibility : VIS_DEFAULT);
}

static void macho_global_zeros(void *ctx, uint32_t count) {
    MachObject *obj = ctx;
    macho_append(obj->current, NULL, count);
}

static void macho_global_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    MachObject *obj = ctx;
    macho_append(obj->current, bytes, count);
}

static void macho_global_pointer(void *ctx, const GlobalInit *init) {
    MachObject *obj = ctx;
    char local[32];
    ArmSymbolRef symbol = pointer_init_symbol(init, local);
    char point[48];
    macho_resolve_point(obj, &symbol, point, sizeof(point));
    macho_pointer(obj->current, macho_reference(obj, symbol), (uint64_t)symbol.addend);
}

static void macho_global_static_bss(void *ctx, uint32_t size) {
    MachObject *obj = ctx;
    MachSection *bss = &obj->sections[M_BSS];
    macho_align(bss, 16);
    macho_define(obj, "", ARM_ASM_LOCAL "cf_static_bss", M_BSS,
                 (uint32_t)bss->header.size, false, false, VIS_DEFAULT);
    macho_append(bss, NULL, size);
}

static const CfObjectGlobals macho_global_writer = {
    macho_global_begin, macho_global_zeros, macho_global_bytes, macho_global_pointer, NULL,
    macho_global_static_bss,
};

static uint32_t macho_min_version(void) {
    unsigned major = 0, minor = 0, patch = 0;
    const char *target = cf_safe_getenv("MACOSX_DEPLOYMENT_TARGET");
    if (target && sscanf(target, "%u.%u.%u", &major, &minor, &patch) > 0 &&
        major <= 65535 && minor <= 255 && patch <= 255)
        return major < 11 ? 11u << 16 : (major << 16) | (minor << 8) | patch;
    unsigned version = __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__;
    return (version / 10000u << 16) | (version / 100u % 100u << 8) | (version % 100u);
}

typedef struct {
    uint32_t id;
    const char *name;
} MachSymbolOrder;

static int macho_compare_symbol(const void *ap, const void *bp) {
    const MachSymbolOrder *a = ap, *b = bp;
    return strcmp(a->name, b->name);
}

static uint32_t g_macho_platform = PLATFORM_MACOS;

static unsigned macho_sections(const MachObject *obj) {
    unsigned base = M_SECTION_COUNT + (CF_DEBUG ? DW_SECTIONS : 0);
    return base + (obj->sections[base].header.size != 0);
}

static void macho_debug(MachObject *obj) {
    CfDwarf dw;
    cf_dwarf_build(&dw, 0);
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        DwarfSection *s = &dw.section[i];
        MachSection *dest = &obj->sections[M_SECTION_COUNT + i];
        strcpy(dest->header.segname, "__DWARF");
        snprintf(dest->header.sectname, sizeof(dest->header.sectname), "__%s", cf_dwarf_names[i] + 1);
        dest->header.flags = S_ATTR_DEBUG;
        macho_append(dest, s->bytes, s->size);
        for (unsigned j = 0; j < s->count; j++) {
            DwarfRef ref = s->refs[j];
            if (ref.target != DW_TEXT) continue;
            /* Local relocations carry the original __text offset. dsymutil
             * uses this object address to look up the linked function. */
            macho_reloc(dest, ref.offset, M_TEXT + 1, ARM64_RELOC_UNSIGNED, 3, false);
            dest->relocs[dest->header.nreloc - 1].r_extern = 0;
        }
    }
    cf_dwarf_free(&dw);
}

static bool macho_write(FILE *out, MachObject *obj) {
    unsigned section_count = macho_sections(obj);
    /* Mark sections as splittable at symbol boundaries.  Besides enabling
     * dead-strip, ld64 (observed with ld-1167.5 in Xcode 16.4) only coalesces
     * a weak definition with a strong one from another object when this flag
     * is present; matching clang here is what makes weak functions link. */
    bool split = !(g_cf.cli_flags & CLI_GC_FUNCTIONS) || !arm_object_is_asm();
    struct mach_header_64 header = {
        MH_MAGIC_64, CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, MH_OBJECT, 4,
        sizeof(struct segment_command_64) + section_count * sizeof(struct section_64) +
            sizeof(struct build_version_command) + sizeof(struct symtab_command) +
            sizeof(struct dysymtab_command), split ? MH_SUBSECTIONS_VIA_SYMBOLS : 0, 0,
    };
    uint32_t first = sizeof(header) + header.sizeofcmds;
    struct segment_command_64 segment = {
        .cmd = LC_SEGMENT_64, .cmdsize = sizeof(segment) + section_count * sizeof(struct section_64),
        .fileoff = first, .maxprot = VM_PROT_ALL, .initprot = VM_PROT_ALL, .nsects = section_count,
    };
    struct build_version_command build = {
        .cmd = LC_BUILD_VERSION, .cmdsize = sizeof(build), .platform = g_macho_platform,
        .minos = macho_min_version(),
    };
    uint32_t address = 0, last = first;
    /* Lay out zerofill last, even when DWARF follows it in the section list. */
    for (unsigned i = 0; i <= section_count; i++) {
        if (i == M_BSS) continue;
        struct section_64 *section = &obj->sections[i == section_count ? M_BSS : i].header;
        uint32_t mask = (1u << section->align) - 1;
        address = (address + mask) & ~mask;
        section->addr = address;
        address += (uint32_t)section->size;
        if (section->flags != S_ZEROFILL) {
            section->offset = first + (uint32_t)section->addr;
            last = section->offset + (uint32_t)section->size;
        }
    }
    segment.vmsize = address;
    segment.filesize = last - first;
    uint32_t reloc_start = (last + 7) & ~7u, offset = reloc_start;
    for (unsigned i = 0; i < section_count; i++) {
        struct section_64 *section = &obj->sections[i].header;
        if (section->nreloc) {
            section->reloff = offset;
            offset += section->nreloc * sizeof(struct relocation_info);
        }
    }
    uint32_t stroff = offset + obj->symbol_count * sizeof(struct nlist_64);
    struct symtab_command symtab = {
        LC_SYMTAB, sizeof(symtab), offset, obj->symbol_count, stroff, obj->strings_size,
    };
    struct dysymtab_command dynamic = { .cmd = LC_DYSYMTAB, .cmdsize = sizeof(dynamic) };
    for (uint32_t i = 0; i < obj->symbol_count; i++) {
        struct nlist_64 *sym = &obj->symbols[i];
        if (!sym->n_sect) dynamic.nundefsym++;
        else if (sym->n_type & N_EXT) dynamic.nextdefsym++;
        else dynamic.nlocalsym++;
        if (sym->n_sect) sym->n_value += obj->sections[sym->n_sect - 1].header.addr;
    }
    dynamic.iextdefsym = dynamic.nlocalsym;
    dynamic.iundefsym = dynamic.iextdefsym + dynamic.nextdefsym;
    uint32_t *remap = obj->symbol_index;
    MachSymbolOrder *order = malloc(obj->symbol_count * sizeof(*order));
    if (!order) cf_die(0, "cannot allocate Mach-O symbol order");
    uint32_t local = 0, external = dynamic.iextdefsym, undefined = dynamic.iundefsym;
    for (uint32_t i = 0; i < obj->symbol_count; i++) {
        const struct nlist_64 *sym = &obj->symbols[i];
        uint32_t index = !sym->n_sect ? undefined++ : (sym->n_type & N_EXT) ? external++ : local++;
        order[index] = (MachSymbolOrder){i, obj->strings + sym->n_un.n_strx};
    }
    qsort(order + dynamic.iextdefsym, dynamic.nextdefsym, sizeof(*order), macho_compare_symbol);
    qsort(order + dynamic.iundefsym, dynamic.nundefsym, sizeof(*order), macho_compare_symbol);
    for (uint32_t i = 0; i < obj->symbol_count; i++) remap[order[i].id] = i;

    fwrite(&header, sizeof(header), 1, out);
    fwrite(&segment, sizeof(segment), 1, out);
    for (unsigned i = 0; i < section_count; i++)
        fwrite(&obj->sections[i].header, sizeof(struct section_64), 1, out);
    fwrite(&build, sizeof(build), 1, out);
    fwrite(&symtab, sizeof(symtab), 1, out);
    fwrite(&dynamic, sizeof(dynamic), 1, out);
    offset = first;
    for (unsigned i = 0; i < section_count; i++) {
        MachSection *section = &obj->sections[i];
        if (section->header.flags == S_ZEROFILL) continue;
        cf_write_zeros(out, section->header.offset - offset);
        if (section->header.size) fwrite(section->contents, 1, section->header.size, out);
        offset = section->header.offset + (uint32_t)section->header.size;
    }
    cf_write_zeros(out, reloc_start - offset);
    for (unsigned i = 0; i < section_count; i++) {
        MachSection *section = &obj->sections[i];
        uint32_t count = section->header.nreloc;
        if (!count) continue;
        struct relocation_info *relocs = section->relocs;
        for (uint32_t j = 0; j < count; j++) {
            if (relocs[j].r_extern) relocs[j].r_symbolnum = remap[relocs[j].r_symbolnum];
        }
        /* Mach-O stores the relocations in descending address order. */
        for (uint32_t j = 0; j < count / 2; j++) {
            uint32_t other = count - j - 1;
            struct relocation_info tmp = relocs[j];
            relocs[j] = relocs[other];
            relocs[other] = tmp;
        }
        fwrite(relocs, sizeof(*relocs), count, out);
    }
    struct nlist_64 chunk[256];
    for (uint32_t i = 0; i < obj->symbol_count;) {
        uint32_t count = obj->symbol_count - i;
        if (count > sizeof(chunk) / sizeof(*chunk)) count = sizeof(chunk) / sizeof(*chunk);
        for (uint32_t j = 0; j < count; j++) chunk[j] = obj->symbols[order[i + j].id];
        fwrite(chunk, sizeof(*chunk), count, out);
        i += count;
    }
    fwrite(obj->strings, 1, obj->strings_size, out);
    free(order);
    return !ferror(out);
}

bool cf_arm64_write_macho_platform(FILE *out, uint32_t platform) {
    g_macho_platform = platform;
    return cf_arm64_write_macho(out);
}

static void macho_free_object(MachObject *obj) {
    for (unsigned i = 0; i < macho_sections(obj); i++) {
        if (i != M_TEXT && i != M_CONST) free(obj->sections[i].contents);
        free(obj->sections[i].relocs);
    }
    free(obj->symbols);
    free(obj->symbol_index);
    free(obj->strings);
    memset(obj, 0, sizeof(*obj));
}

static bool macho_build_object(MachObject *obj) {
    memset(obj, 0, sizeof(*obj));
    obj->sections[M_TEXT].header = (struct section_64){ .sectname = "__text", .segname = "__TEXT",
        .align = 3, .flags = S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS };
    obj->sections[M_CONST].header = (struct section_64){ .sectname = "__const", .segname = "__TEXT",
        .align = 4 };
    obj->sections[M_DATA].header = (struct section_64){ .sectname = "__data", .segname = "__DATA" };
    if (arm64_elf_tls_target()) {
        obj->sections[M_TLS].header = (struct section_64){ .sectname = "__tdata", .segname = "__DATA",
            .flags = S_THREAD_LOCAL_REGULAR };
        obj->sections[M_TLV].header = (struct section_64){ .sectname = "__tbss", .segname = "__DATA",
            .flags = S_ZEROFILL };
    } else {
        obj->sections[M_TLV].header = (struct section_64){ .sectname = "__thread_vars", .segname = "__DATA",
            .flags = S_THREAD_LOCAL_VARIABLES };
        obj->sections[M_TLS].header = (struct section_64){ .sectname = "__thread_data", .segname = "__DATA",
            .flags = S_THREAD_LOCAL_REGULAR };
    }
    obj->sections[M_BSS].header = (struct section_64){ .sectname = "__bss", .segname = "__DATA",
        .flags = S_ZEROFILL };
    uint32_t init_count = 0;
    (void)cf_global_initializers(&init_count);
    /* Every addend-based reference may need one local symbol at its exact
     * offset, plus the label/point names themselves. */
    size_t sym_limit = (size_t)g_cf.core_count + g_cf.extern_count + 2 * g_cf.global_count +
                       g_cf.str_used / ARM_ASM_STRING_SPAN + s_reloc_count + init_count + 64;
    obj->index_cap = 16;
    while (obj->index_cap < 2 * sym_limit) obj->index_cap *= 2;
    obj->symbol_index = calloc(obj->index_cap, sizeof(*obj->symbol_index));
    obj->symbol_cap = (uint32_t)sym_limit;
    obj->symbols = malloc((size_t)obj->symbol_cap * sizeof(*obj->symbols));
    if (!obj->symbol_index || !obj->symbols) cf_die(0, "cannot allocate Mach-O symbols");
    obj->strings = object_reserve(NULL, &obj->strings_cap, 1, 1);
    obj->strings[0] = 0;
    obj->strings_size = 1;

    obj->sections[M_TEXT].contents = g_cf.jit_buf;
    obj->sections[M_TEXT].header.size = g_cf.jit_len;
    obj->sections[M_CONST].contents = (uint8_t *)g_cf.str_pool;
    obj->sections[M_CONST].header.size = g_cf.str_used;
    macho_define(obj, "", ARM_ASM_CODE, M_TEXT, 0, false, false, VIS_DEFAULT);
    macho_define(obj, "", ARM_ASM_STRINGS, M_CONST, 0, false, false, VIS_DEFAULT);
    for (uint32_t i = ARM_ASM_STRING_SPAN; i < g_cf.str_used; i += ARM_ASM_STRING_SPAN) {
        char local[32];
        snprintf(local, sizeof(local), ARM_ASM_STRINGS "_%u", i / ARM_ASM_STRING_SPAN);
        macho_define(obj, "", local, M_CONST, i, false, false, VIS_DEFAULT);
    }
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined || (core->is_static && !CF_DEBUG &&
            (arm_object_is_asm() || !(g_cf.cli_flags & CLI_GC_FUNCTIONS))))
            continue;
        char local[32];
        const char *prefix;
        const char *name = object_core_name(i, local, &prefix);
        macho_define(obj, prefix, name, M_TEXT, core->jit_offset,
                     !core->is_static, core->weak, core->visibility);
        if (core->macho_initializer) {
            MachSection *init = &obj->sections[M_SECTION_COUNT + (CF_DEBUG ? DW_SECTIONS : 0)];
            if (!init->header.size)
                init->header = (struct section_64){ .sectname = "__mod_init_func", .segname = "__DATA",
                    .align = 3, .flags = 0x9 /* S_MOD_INIT_FUNC_POINTERS */ };
            macho_pointer(init, macho_symbol(obj, prefix, name), 0);
        }
    }
    bool ok = cf_object_write_globals(obj, &macho_global_writer);
    if (ok) {
        /* Emission may leave the MAP_JIT mapping read/execute only. */
        cf_fabric_write_enable();
        macho_code_relocs(obj);
        cf_fabric_exec_enable();
    }
    return ok;
}

bool cf_arm64_write_macho(FILE *out) {
    MachObject obj;
    bool ok = macho_build_object(&obj);
    if (ok && CF_DEBUG) macho_debug(&obj);
    if (ok) ok = macho_write(out, &obj);
    macho_free_object(&obj);
    return ok;
}

#include "bitstream_arm64_macho_exec.inc"
