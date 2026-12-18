/* Native Linux ARM64 objects use the emitter's machine code and fixups. */
#ifdef __APPLE__
#include "cf_elf.h"
#else
#include <elf.h>
#endif

enum {
    E_NULL, E_TEXT, E_RODATA, E_DATA, E_BSS, E_INIT, E_STACK,
    E_RELA_TEXT, E_RELA_DATA, E_RELA_INIT,
    E_TDATA, E_TBSS, E_RELA_TDATA, E_RELA_TBSS,
    E_SYMTAB, E_STRTAB, E_SHSTRTAB, E_COUNT
};

typedef struct {
    Elf64_Shdr header;
    void *data;
    size_t capacity;
} ArmElfSection;

typedef struct {
    uint32_t offset;
    uint32_t core;
    unsigned section;
    uint32_t symbol;
} ElfFunction;

typedef struct {
    ArmElfSection *sections;
    unsigned section_count;
    ElfFunction *functions;
    unsigned function_count;
    Elf64_Sym *symbols;
    uint32_t *index;
    size_t index_capacity;
    uint32_t symbol_count;
    unsigned current;
    unsigned current_reloc;
} ArmElfObject;

static void elf_append(ArmElfSection *section, const void *data, size_t size) {
    size_t offset = section->header.sh_size;
    section->header.sh_size += size;
    if (!size || section->header.sh_type == SHT_NOBITS) return;
    section->data = object_reserve(section->data, &section->capacity, offset + size, 1);
    char *dest = (char *)section->data + offset;
    if (data) memcpy(dest, data, size);
    else memset(dest, 0, size);
}

static uint32_t elf_string(ArmElfSection *section, const char *name) {
    uint32_t offset = (uint32_t)section->header.sh_size;
    elf_append(section, name, strlen(name) + 1);
    return offset;
}

static unsigned elf_add_section(ArmElfObject *obj, const char *name, Elf64_Shdr header) {
    if (obj->section_count >= SHN_LORESERVE - 1) cf_die(0, "too many ELF sections");
    unsigned id = obj->section_count++;
    header.sh_name = elf_string(&obj->sections[E_SHSTRTAB], name);
    obj->sections[id].header = header;
    return id;
}

static Elf64_Shdr elf_reloc_header(unsigned target) {
    return (Elf64_Shdr){
        .sh_type = SHT_RELA, .sh_flags = SHF_INFO_LINK, .sh_addralign = 8,
        .sh_entsize = sizeof(Elf64_Rela), .sh_link = E_SYMTAB, .sh_info = target,
    };
}

static uint32_t elf_symbol(ArmElfObject *obj, const char *name) {
    ArmElfSection *strings = &obj->sections[E_STRTAB];
    size_t slot = cf_str_hash(cf_str_cstr(name)) & (obj->index_capacity - 1);
    while (obj->index[slot]) {
        uint32_t id = obj->index[slot];
        if (!strcmp((const char *)strings->data + obj->symbols[id].st_name, name)) return id;
        slot = (slot + 1) & (obj->index_capacity - 1);
    }
    uint32_t id = obj->symbol_count++;
    if (id >= obj->index_capacity / 2) cf_die(0, "too many ELF symbols");
    obj->index[slot] = id;
    obj->symbols[id] = (Elf64_Sym){ .st_name = elf_string(strings, name),
                                   .st_info = ELF64_ST_INFO(STB_GLOBAL, STT_NOTYPE) };
    return id;
}

static unsigned elf_visibility(uint8_t visibility) {
    switch (visibility) {
    case VIS_HIDDEN: return STV_HIDDEN;
    case VIS_PROTECTED: return STV_PROTECTED;
    case VIS_INTERNAL: return STV_INTERNAL;
    default: return STV_DEFAULT;
    }
}

static void elf_define(ArmElfObject *obj, const char *name, unsigned section, unsigned binding,
                       unsigned type, uint8_t visibility, uint64_t value, uint64_t size) {
    Elf64_Sym *sym = &obj->symbols[elf_symbol(obj, name)];
    sym->st_shndx = (Elf64_Section)section;
    sym->st_info = ELF64_ST_INFO(binding, type);
    sym->st_other = (unsigned char)elf_visibility(visibility);
    sym->st_value = value;
    sym->st_size = size;
}

static const ElfFunction *elf_function_at(const ArmElfObject *obj, uint32_t offset) {
    unsigned low = 0, high = obj->function_count;
    if (!high || offset < obj->functions[0].offset) return NULL;
    while (low + 1 < high) {
        unsigned middle = low + (high - low) / 2;
        if (obj->functions[middle].offset <= offset) low = middle;
        else high = middle;
    }
    return &obj->functions[low];
}

static uint32_t elf_reference(ArmElfObject *obj, ArmSymbolRef *target) {
    if (obj->function_count && !strcmp(target->name, ARM_ASM_CODE)) {
        const ElfFunction *fn = elf_function_at(obj, (uint32_t)target->addend);
        if (fn) {
            target->addend -= fn->offset;
            return fn->symbol;
        }
    }
    uint32_t id = elf_symbol(obj, target->name);
    Elf64_Sym *sym = &obj->symbols[id];
    if (target->external && sym->st_shndx == SHN_UNDEF) {
        if (target->external->visibility > VIS_DEFAULT)
            sym->st_other = (unsigned char)elf_visibility(target->external->visibility);
        if (target->external->weak_undefined)
            sym->st_info = ELF64_ST_INFO(STB_WEAK,
                target->external->thread_local ? STT_TLS : STT_NOTYPE);
        else if (target->external->thread_local)
            sym->st_info = ELF64_ST_INFO(STB_GLOBAL, STT_TLS);
    }
    return id;
}

static void elf_reloc(ArmElfSection *section, uint64_t offset, uint32_t symbol,
                      unsigned type, int64_t addend) {
    Elf64_Rela reloc = { .r_offset = offset, .r_info = ELF64_R_INFO(symbol, type), .r_addend = addend };
    elf_append(section, &reloc, sizeof(reloc));
}

static void elf_code_relocs(ArmElfObject *obj) {
    for (uint32_t i = 0; i < s_reloc_count; i++) {
        const ArmReloc *reloc = &s_relocs[i];
        ArmElfSection *relocs = &obj->sections[E_RELA_TEXT];
        uint32_t offset = reloc->offset;
        const ElfFunction *fn = elf_function_at(obj, offset);
        if (fn) {
            relocs = &obj->sections[fn->section + 1];
            offset -= fn->offset;
        }
        char local[32];
        bool got;
        ArmSymbolRef target = arm_reloc_symbol(reloc, local, &got);
        uint32_t id = elf_reference(obj, &target);
        if (reloc->kind == RELOC_CALL || reloc->kind == RELOC_CALL_EXTERN || reloc->kind == RELOC_TAIL) {
            unsigned type = reloc->kind == RELOC_TAIL ? R_AARCH64_JUMP26 : R_AARCH64_CALL26;
            elf_reloc(relocs, offset, id, type, target.addend);
            continue;
        }
        if (reloc->kind == RELOC_TLSGD || reloc->kind == RELOC_EXTERN_TLSGD) {
            elf_reloc(relocs, offset, id, R_AARCH64_TLSGD_ADR_PAGE21, target.addend);
            elf_reloc(relocs, offset + 4, id, R_AARCH64_TLSGD_ADD_LO12_NC, target.addend);
            continue;
        }
        if (reloc->kind == RELOC_TLSDESC || reloc->kind == RELOC_EXTERN_TLSDESC) {
            if (g_cf.target_os == CF_OS_OPENBSD) {
                fprintf(stderr, "cfabric: TLSDESC is not supported for OpenBSD\n");
                return;
            }
            elf_reloc(relocs, offset, id, R_AARCH64_TLSDESC_ADR_PAGE21, target.addend);
            elf_reloc(relocs, offset + 4, id, R_AARCH64_TLSDESC_LD64_LO12, target.addend);
            elf_reloc(relocs, offset + 8, id, R_AARCH64_TLSDESC_ADD_LO12, target.addend);
            elf_reloc(relocs, offset + 12, id, R_AARCH64_TLSDESC_CALL, target.addend);
            continue;
        }
        if (reloc->kind == RELOC_TLS || reloc->kind == RELOC_EXTERN_TLS) {
            uint32_t rd = reloc->reg;
            uint32_t load = 0xF9400000u | (rd << 5) | rd; /* ldr x0, [x0] */
            memcpy(g_cf.jit_buf + reloc->offset + 4, &load, sizeof(load));
            elf_reloc(relocs, offset, id, R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21, target.addend);
            elf_reloc(relocs, offset + 4, id, R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC, target.addend);
            continue;
        }
        if (reloc->kind == RELOC_GLOBAL_LDST) {
            static const unsigned ldst_types[4] = {
                R_AARCH64_LDST8_ABS_LO12_NC, R_AARCH64_LDST16_ABS_LO12_NC,
                R_AARCH64_LDST32_ABS_LO12_NC, R_AARCH64_LDST64_ABS_LO12_NC,
            };
            elf_reloc(relocs, offset, id, R_AARCH64_ADR_PREL_PG_HI21, target.addend);
            elf_reloc(relocs, offset + 4, id, ldst_types[reloc->reg & 3u], target.addend);
            continue;
        }
        if (got) {
            uint32_t rd = reloc->reg;
            uint32_t instruction = 0xF9400000u | (rd << 5) | rd;
            memcpy(g_cf.jit_buf + reloc->offset + 4, &instruction, sizeof(instruction));
        }
        elf_reloc(relocs, offset, id, got ? R_AARCH64_ADR_GOT_PAGE : R_AARCH64_ADR_PREL_PG_HI21, target.addend);
        elf_reloc(relocs, offset + 4, id, got ? R_AARCH64_LD64_GOT_LO12_NC : R_AARCH64_ADD_ABS_LO12_NC, target.addend);
    }
}

static void elf_global_begin(void *ctx, const GlobalVar *var, bool initialized) {
    ArmElfObject *obj = ctx;
    bool tls = var->thread_local;
    unsigned section = tls ? (initialized ? E_TDATA : E_TBSS)
                           : (initialized ? E_DATA : E_BSS);
    obj->current_reloc = tls ? (initialized ? E_RELA_TDATA : E_RELA_TBSS) : E_RELA_DATA;
    if ((g_cf.cli_flags & CLI_GC_FUNCTIONS) && !tls) {
        char name[32];
        snprintf(name, sizeof(name), "%s.cf.%u", initialized ? ".data" : ".bss",
                 (unsigned)(var - g_cf.globals));
        section = elf_add_section(obj, name, obj->sections[section].header);
        obj->sections[section].header.sh_size = 0;
        obj->current_reloc = 0;
    }
    obj->current = section;
    ArmElfSection *out = &obj->sections[section];
    unsigned align = var->alignment ? var->alignment : cf_type_align(var->type);
    if (align > out->header.sh_addralign) out->header.sh_addralign = align;
    elf_append(out, NULL, (0u - out->header.sh_size) & (align - 1));
    char local[32];
    const char *prefix;
    const char *name = object_global_name((uint32_t)(var - g_cf.globals), local, &prefix);
    elf_define(obj, name, section, var->is_static ? STB_LOCAL : var->weak ? STB_WEAK : STB_GLOBAL,
               tls ? STT_TLS : STT_OBJECT, var->visibility, out->header.sh_size, var->byte_size);
}

static void elf_global_zeros(void *ctx, uint32_t count) {
    ArmElfObject *obj = ctx;
    elf_append(&obj->sections[obj->current], NULL, count);
}

static void elf_global_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    ArmElfObject *obj = ctx;
    elf_append(&obj->sections[obj->current], bytes, count);
}

static void elf_global_pointer(void *ctx, const GlobalInit *init) {
    ArmElfObject *obj = ctx;
    char local[32];
    ArmSymbolRef target = pointer_init_symbol(init, local);
    uint32_t id = elf_reference(obj, &target);
    ArmElfSection *data = &obj->sections[obj->current];
    if (!obj->current_reloc) {
        char name[48];
        snprintf(name, sizeof(name), ".rela%s",
                 (const char *)obj->sections[E_SHSTRTAB].data + data->header.sh_name);
        obj->current_reloc = elf_add_section(obj, name, elf_reloc_header(obj->current));
    }
    elf_reloc(&obj->sections[obj->current_reloc], data->header.sh_size, id, R_AARCH64_ABS64, target.addend);
    elf_append(data, NULL, sizeof(uint64_t));
}

static void elf_global_static_bss(void *ctx, uint32_t size) {
    ArmElfObject *obj = ctx;
    ArmElfSection *out = &obj->sections[E_BSS];
    if (16u > out->header.sh_addralign) out->header.sh_addralign = 16u;
    elf_append(out, NULL, (0u - out->header.sh_size) & 15u);
    elf_define(obj, ARM_ASM_LOCAL "cf_static_bss", E_BSS, STB_LOCAL,
               STT_OBJECT, VIS_DEFAULT, out->header.sh_size, size);
    elf_append(out, NULL, size);
}

static const CfObjectGlobals elf_global_writer = {
    elf_global_begin, elf_global_zeros, elf_global_bytes, elf_global_pointer, NULL,
    elf_global_static_bss,
};

static void elf_debug(ArmElfObject *obj) {
    CfDwarf dw;
    cf_dwarf_build(&dw, 0);
    unsigned ids[DW_SECTIONS], symbols[DW_SECTIONS];
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        ids[i] = elf_add_section(obj, cf_dwarf_names[i],
                                  (Elf64_Shdr){.sh_type = SHT_PROGBITS, .sh_addralign = 1});
        symbols[i] = obj->symbol_count++;
        obj->symbols[symbols[i]] = (Elf64_Sym){
            .st_shndx = (Elf64_Section)ids[i], .st_info = ELF64_ST_INFO(STB_LOCAL, STT_SECTION)
        };
    }
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        DwarfSection *s = &dw.section[i];
        if (s->count) {
            char name[32];
            snprintf(name, sizeof(name), ".rela%s", cf_dwarf_names[i]);
            unsigned rel = elf_add_section(obj, name, elf_reloc_header(ids[i]));
            for (unsigned j = 0; j < s->count; j++) {
                DwarfRef ref = s->refs[j];
                if (ref.target == DW_TEXT) {
                    ArmSymbolRef target = {.name = ARM_ASM_CODE, .addend = g_cf.cores[ref.core].jit_offset};
                    uint32_t sym = elf_reference(obj, &target);
                    elf_reloc(&obj->sections[rel], ref.offset, sym, R_AARCH64_ABS64, target.addend + ref.addend);
                    cf_dwarf_patch(s, ref.offset, 0, 8);
                } else {
                    elf_reloc(&obj->sections[rel], ref.offset, symbols[ref.target], R_AARCH64_ABS32, 0);
                }
            }
        }
        elf_append(&obj->sections[ids[i]], s->bytes, s->size);
    }
    cf_dwarf_free(&dw);
}

static void elf_finish_symbols(ArmElfObject *obj) {
    ArmElfSection *out = &obj->sections[E_SYMTAB];
    uint32_t *remap = obj->index;
    uint32_t index = 0;
    for (unsigned pass = 0; pass < 2; pass++) {
        for (uint32_t id = 0; id < obj->symbol_count; id++) {
            const Elf64_Sym *sym = &obj->symbols[id];
            if ((ELF64_ST_BIND(sym->st_info) == STB_LOCAL) != (pass == 0)) continue;
            remap[id] = index++;
            elf_append(out, sym, sizeof(*sym));
        }
        if (pass == 0) out->header.sh_info = index;
    }
    for (unsigned i = 1; i < obj->section_count; i++) {
        ArmElfSection *section = &obj->sections[i];
        if (section->header.sh_type != SHT_RELA) continue;
        Elf64_Rela *relocs = section->data;
        size_t count = section->header.sh_size / sizeof(*relocs);
        for (size_t j = 0; j < count; j++) {
            uint32_t old = ELF64_R_SYM(relocs[j].r_info);
            relocs[j].r_info = ELF64_R_INFO(remap[old], ELF64_R_TYPE(relocs[j].r_info));
        }
    }
}

static uint8_t g_elf_osabi = ELFOSABI_NONE;

static int elf_compare_function(const void *left, const void *right) {
    uint32_t a = ((const ElfFunction *)left)->offset;
    uint32_t b = ((const ElfFunction *)right)->offset;
    return (a > b) - (a < b);
}

static void elf_split_text(ArmElfObject *obj) {
    /* Standalone assembly can use raw branches or fall through named labels.
     * Keep its text together. Compiler-generated functions have relocations
     * for every reference that crosses a function boundary. */
    if (arm_object_is_asm()) return;

    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (core->is_defined && core->jit_offset < g_cf.jit_len)
            obj->functions[obj->function_count++] = (ElfFunction){.offset = core->jit_offset, .core = i};
    }
    if (!obj->function_count) return;
    qsort(obj->functions, obj->function_count, sizeof(*obj->functions), elf_compare_function);
    obj->sections[E_TEXT].header.sh_size = obj->functions[0].offset;
    for (unsigned i = 0; i < obj->function_count; i++) {
        ElfFunction *fn = &obj->functions[i];
        const IPCore *core = &g_cf.cores[fn->core];
        uint32_t end = i + 1 < obj->function_count ? obj->functions[i + 1].offset : g_cf.jit_len;
        uint32_t size = end - fn->offset;
        char section[32], reloc[48], mapping[32], local[32];
        snprintf(section, sizeof(section), ".text.cf.%u", fn->core);
        snprintf(reloc, sizeof(reloc), ".rela%s", section);
        snprintf(mapping, sizeof(mapping), "$x.%u", fn->core);
        fn->section = elf_add_section(obj, section, (Elf64_Shdr){
            .sh_type = SHT_PROGBITS, .sh_flags = SHF_ALLOC | SHF_EXECINSTR,
            .sh_addralign = 8, .sh_size = size,
        });
        obj->sections[fn->section].data = g_cf.jit_buf + fn->offset;
        elf_add_section(obj, reloc, elf_reloc_header(fn->section));
        elf_define(obj, mapping, fn->section, STB_LOCAL, STT_NOTYPE, VIS_DEFAULT, 0, 0);
        fn->symbol = elf_symbol(obj, mapping);
        const char *prefix;
        const char *name = object_core_name(fn->core, local, &prefix);
        unsigned binding = core->is_static ? STB_LOCAL : core->weak ? STB_WEAK : STB_GLOBAL;
        elf_define(obj, name, fn->section, binding, STT_FUNC, core->visibility, 0, size);
    }
}

static bool elf_write(FILE *out, ArmElfObject *obj) {
    Elf64_Ehdr header = {
        .e_ident = { ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3, ELFCLASS64, ELFDATA2LSB, EV_CURRENT },
        .e_type = ET_REL, .e_machine = EM_AARCH64, .e_version = EV_CURRENT,
        .e_ehsize = sizeof(Elf64_Ehdr), .e_shentsize = sizeof(Elf64_Shdr),
        .e_shnum = (Elf64_Half)obj->section_count, .e_shstrndx = E_SHSTRTAB,
    };
    uint64_t offset = sizeof(header);
    for (unsigned i = 1; i < obj->section_count; i++) {
        Elf64_Shdr *sh = &obj->sections[i].header;
        uint64_t mask = sh->sh_addralign - 1;
        sh->sh_offset = (offset + mask) & ~mask;
        if (sh->sh_type != SHT_NOBITS) offset = sh->sh_offset + sh->sh_size;
    }
    header.e_ident[EI_OSABI] = g_elf_osabi;
    header.e_shoff = (offset + 7) & ~UINT64_C(7);
    fwrite(&header, sizeof(header), 1, out);
    offset = sizeof(header);
    for (unsigned i = 1; i < obj->section_count; i++) {
        const ArmElfSection *section = &obj->sections[i];
        const Elf64_Shdr *sh = &section->header;
        if (sh->sh_type == SHT_NOBITS) continue;
        cf_write_zeros(out, sh->sh_offset - offset);
        if (sh->sh_size) fwrite(section->data, 1, sh->sh_size, out);
        offset = sh->sh_offset + sh->sh_size;
    }
    cf_write_zeros(out, header.e_shoff - offset);
    for (unsigned i = 0; i < obj->section_count; i++)
        fwrite(&obj->sections[i].header, sizeof(Elf64_Shdr), 1, out);
    return !ferror(out);
}

bool cf_arm64_write_elf_osabi(FILE *out, uint8_t osabi) {
    g_elf_osabi = osabi;
    return cf_arm64_write_elf(out);
}

bool cf_arm64_write_elf(FILE *out) {
    static const char *const section_names[E_COUNT] = {
        "", ".text", ".rodata", ".data", ".bss", ".init_array", ".note.GNU-stack",
        ".rela.text", ".rela.data", ".rela.init_array",
        ".tdata", ".tbss", ".rela.tdata", ".rela.tbss",
        ".symtab", ".strtab", ".shstrtab",
    };
    ArmElfSection sections[E_COUNT] = {
        [E_TEXT] = { { .sh_type = SHT_PROGBITS, .sh_flags = SHF_ALLOC | SHF_EXECINSTR,
                       .sh_addralign = 8, .sh_size = g_cf.jit_len }, g_cf.jit_buf, 0 },
        [E_RODATA] = { { .sh_type = SHT_PROGBITS, .sh_flags = SHF_ALLOC,
                         .sh_addralign = 16, .sh_size = g_cf.str_used }, g_cf.str_pool, 0 },
        [E_DATA] = { .header = { .sh_type = SHT_PROGBITS, .sh_flags = SHF_ALLOC | SHF_WRITE, .sh_addralign = 1 } },
        [E_BSS] = { .header = { .sh_type = SHT_NOBITS, .sh_flags = SHF_ALLOC | SHF_WRITE, .sh_addralign = 1 } },
        [E_INIT] = { .header = { .sh_type = SHT_INIT_ARRAY, .sh_flags = SHF_ALLOC | SHF_WRITE,
                       .sh_addralign = 8, .sh_entsize = 8 } },
        [E_STACK] = { .header = { .sh_type = SHT_PROGBITS, .sh_addralign = 1 } },
        [E_TDATA] = { .header = { .sh_type = SHT_PROGBITS,
                       .sh_flags = SHF_ALLOC | SHF_WRITE | SHF_TLS, .sh_addralign = 1 } },
        [E_TBSS] = { .header = { .sh_type = SHT_NOBITS,
                       .sh_flags = SHF_ALLOC | SHF_WRITE | SHF_TLS, .sh_addralign = 1 } },
        [E_SYMTAB] = { .header = { .sh_type = SHT_SYMTAB, .sh_link = E_STRTAB, .sh_addralign = 8,
                         .sh_entsize = sizeof(Elf64_Sym) } },
        [E_STRTAB] = { .header = { .sh_type = SHT_STRTAB, .sh_addralign = 1 } },
        [E_SHSTRTAB] = { .header = { .sh_type = SHT_STRTAB, .sh_addralign = 1 } },
    };
    ArmElfObject obj = {.sections = sections, .section_count = E_COUNT};
    bool gc = (g_cf.cli_flags & CLI_GC_FUNCTIONS) != 0;
    if (gc || CF_DEBUG) {
        size_t capacity = E_COUNT + (gc ? 2 * ((size_t)g_cf.core_count + g_cf.global_count) : 0)
                         + (CF_DEBUG ? 2 * DW_SECTIONS : 0);
        obj.sections = calloc(capacity, sizeof(*obj.sections));
        if (gc) obj.functions = calloc(g_cf.core_count ? g_cf.core_count : 1, sizeof(*obj.functions));
        if (!obj.sections || (gc && !obj.functions)) cf_die(0, "cannot allocate ELF function sections");
        memcpy(obj.sections, sections, sizeof(sections));
    }
    for (unsigned i = E_RELA_TEXT; i <= E_RELA_INIT; i++) {
        static const unsigned targets[] = { E_TEXT, E_DATA, E_INIT };
        obj.sections[i].header = elf_reloc_header(targets[i - E_RELA_TEXT]);
    }
    obj.sections[E_RELA_TDATA].header = elf_reloc_header(E_TDATA);
    obj.sections[E_RELA_TBSS].header = elf_reloc_header(E_TBSS);
    for (unsigned i = 0; i < E_COUNT; i++)
        obj.sections[i].header.sh_name = elf_string(&obj.sections[E_SHSTRTAB], section_names[i]);
    elf_string(&obj.sections[E_STRTAB], "");
    size_t symbol_limit = g_cf.global_count + (gc ? 2 : 1) * g_cf.core_count + g_cf.extern_count + 8 + (CF_DEBUG ? DW_SECTIONS : 0);
    obj.index_capacity = 16;
    while (obj.index_capacity < symbol_limit * 2) obj.index_capacity *= 2;
    obj.index = calloc(obj.index_capacity, sizeof(*obj.index));
    obj.symbols = malloc(obj.index_capacity / 2 * sizeof(*obj.symbols));
    if (!obj.index || !obj.symbols) cf_die(0, "cannot allocate ELF symbols");
    obj.symbols[0] = (Elf64_Sym){0};
    obj.symbol_count = 1;

    bool object = (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
    elf_define(&obj, "$x", E_TEXT, STB_LOCAL, STT_NOTYPE, VIS_DEFAULT, 0, 0);
    elf_define(&obj, ARM_ASM_CODE, E_TEXT, STB_LOCAL, STT_NOTYPE, VIS_DEFAULT, 0, 0);
    elf_define(&obj, ARM_ASM_STRINGS, E_RODATA, STB_LOCAL, STT_NOTYPE, VIS_DEFAULT, 0, 0);
    if (gc) elf_split_text(&obj);
    if (!obj.function_count) {
        for (uint32_t i = 0; i < g_cf.core_count; i++) {
            const IPCore *core = &g_cf.cores[i];
            if (object ? (!core->is_defined || core->is_static) : i != (uint32_t)g_cf.main_core_id) continue;
            elf_define(&obj, core->name, E_TEXT, core->weak ? STB_WEAK : STB_GLOBAL,
                       STT_FUNC, core->visibility, core->jit_offset, 0);
        }
    }
    bool ok = true;
    if (object) {
        ok = cf_object_write_globals(&obj, &elf_global_writer);
    } else {
        obj.sections[E_BSS].header.sh_addralign = 16;
        obj.sections[E_BSS].header.sh_size = g_cf.data_used;
        elf_define(&obj, ARM_ASM_DATA, E_BSS, STB_LOCAL, STT_NOTYPE, VIS_DEFAULT, 0, 0);
        if (g_cf.init_core_id >= 0) {
            elf_reloc(&obj.sections[E_RELA_INIT], 0, elf_symbol(&obj, ARM_ASM_CODE), R_AARCH64_ABS64,
                      g_cf.cores[g_cf.init_core_id].jit_offset);
            elf_append(&obj.sections[E_INIT], NULL, sizeof(uint64_t));
        }
    }
    if (ok) {
        cf_fabric_write_enable();
        elf_code_relocs(&obj);
        cf_fabric_exec_enable();
        if (CF_DEBUG) elf_debug(&obj);
        elf_finish_symbols(&obj);
        ok = elf_write(out, &obj);
    }
    for (unsigned i = E_DATA; i < obj.section_count; i++) {
        if (!(obj.sections[i].header.sh_flags & SHF_EXECINSTR)) free(obj.sections[i].data);
    }
    if (gc || CF_DEBUG) free(obj.sections);
    free(obj.functions);
    free(obj.symbols);
    free(obj.index);
    return ok;
}
