/* Shared text layout for ELF32 REL and RELA writers. Each backend supplies
 * its relocation type and symbol spelling. */
typedef struct {
    uint32_t core, name, offset, size;
    Elf32TextRel *rels;
    uint32_t nrel, cap, rel_name, rel_off;
    uint16_t rel_sec;
} FSec;

static int compare_text_section(const void *ap, const void *bp) {
    const FSec *a = ap, *b = bp;
    if (a->offset != b->offset) return a->offset < b->offset ? -1 : 1;
    return (a->core > b->core) - (a->core < b->core);
}

static FSec *elf32_text_sections(Buf *strings, uint32_t *count) {
    FSec *sections = calloc(g_cf.core_count ? g_cf.core_count : 1, sizeof(*sections));
    if (!sections) cf_die(0, "ELF32 object: out of memory");
    uint32_t n = 0;
    bool sorted = true;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!cf_core_has_body(core) || core->jit_offset >= g_cf.jit_len) continue;
        if (n && sections[n - 1].offset > core->jit_offset) sorted = false;
        sections[n++] = (FSec){.core = c, .offset = core->jit_offset};
    }
    if (!sorted) qsort(sections, n, sizeof(*sections), compare_text_section);

    /* Aliases at the same offset share the next strictly greater boundary. */
    buf_bytes(strings, "", 1);
    for (uint32_t i = 0, next = 0; i < n; i++) {
        FSec *s = &sections[i];
        while (next < n && sections[next].offset == s->offset) next++;
        s->size = (next < n ? sections[next].offset : g_cf.jit_len) - s->offset;
        core_symbol_name(s->core, s_cur_name, sizeof(s_cur_name));
        char name[CF_IDENT_SIZE + 16];
        const IPCore *core = &g_cf.cores[s->core];
        if (core->section)
            snprintf(name, sizeof(name), "%s", g_cf.str_pool + core->section - 1);
        else
            snprintf(name, sizeof(name), ".text.%s", s_cur_name);
        s->name = str_intern(strings, name);
    }
    *count = n;
    return sections;
}

/* Most fixups belong to the same or following section. For out-of-order
 * fixups find the first section whose end is strictly past the offset. */
static FSec *elf32_fixup_section(FSec *sections, uint32_t n, uint32_t *cursor, uint32_t off) {
    uint32_t i = *cursor;
    if (i < n && off >= sections[i].offset + sections[i].size) i++;
    if (i >= n || off - sections[i].offset >= sections[i].size) {
        uint32_t hi = n;
        i = 0;
        while (i < hi) {
            uint32_t mid = i + (hi - i) / 2;
            if (sections[mid].offset + sections[mid].size <= off) i = mid + 1;
            else hi = mid;
        }
        if (i == n || off < sections[i].offset)
            cf_die(0, "ELF32 object: fixup at %u outside function sections", off);
    }
    *cursor = i;
    return &sections[i];
}

static void elf32_reloc_sections(FSec *sections, uint32_t n, Buf *strings, uint16_t *next) {
    for (uint32_t i = 0; i < n; i++) {
        FSec *s = &sections[i];
        if (!s->nrel) continue;
        char name[CF_IDENT_SIZE + 16];
        snprintf(name, sizeof(name), "%s%s", dwarf32_rela() ? ".rela" : ".rel",
                 (const char *)strings->p + s->name);
        s->rel_name = str_intern(strings, name);
        s->rel_sec = (*next)++;
    }
}

static uint32_t elf32_reloc_offsets(FSec *sections, uint32_t n, uint32_t off) {
    for (uint32_t i = 0; i < n; i++) {
        sections[i].rel_off = off;
        off += sections[i].nrel * (uint32_t)sizeof(Elf32TextRel);
    }
    return off;
}

static void elf32_free_sections(FSec *sections, uint32_t n, Buf *strings,
                                Elf32Shdr *sh, Debug32 *debug) {
    for (uint32_t i = 0; i < n; i++) free(sections[i].rels);
    free(sections);
    free(strings->p);
    free(sh);
    if (debug) {
        cf_dwarf_free(&debug->dw);
        free(debug->data.p);
        free(debug);
    }
}

/* The same translation unit can be serialized twice with --debug-file.
 * Retain capacity, never the companion's section contents or symbols. */
static void elf32_prepare_writer(void) {
    s_sym_count = s_grec_count = s_drel_count = s_data_rel_count = 0;
    s_strtab.len = s_data.len = s_bss_len = 0;
    for (uint32_t i = 0; i < s_custom_count; i++) {
        s_custom[i].data.len = 0;
        s_custom[i].nrel = 0;
        s_custom[i].shndx = 0;
        s_custom[i].rel_sec = 0;
    }
    s_cur_custom = NULL;
    free(s_core_sym);
    free(s_global_rec);
    free(s_extern_sym);
    uint32_t core_count = g_cf.core_count;
    uint32_t global_count = g_cf.global_count;
    uint32_t extern_count = g_cf.extern_count;

    s_core_sym   = malloc((core_count ? core_count : 1) * sizeof(int));
    s_global_rec = malloc((global_count ? global_count : 1) * sizeof(int));
    s_extern_sym = malloc((extern_count ? extern_count : 1) * sizeof(int));
    if (!s_core_sym || !s_global_rec || !s_extern_sym) cf_die(0, "ELF32 object: out of memory");
    for (uint32_t i = 0; i < core_count; i++) s_core_sym[i] = -1;
    for (uint32_t i = 0; i < global_count; i++) s_global_rec[i] = -1;
    for (uint32_t i = 0; i < extern_count; i++) s_extern_sym[i] = -1;

    /* Symbol index 0 is reserved by the ELF spec and must be the null
     * symbol.  Without this stub the section symbols start at index 0, and
     * GNU ld resolves any relocation against index 0 to the null symbol:
     * --gc-sections then sees no reference at all, collects .rodata, and
     * every string literal resolves to address 0. */
    sym_add(0, 0, 0, 0, STB_LOCAL_, 0, 0);
}

static uint32_t elf32_emit_symbols(const FSec *fsec, uint32_t nfunc, uint16_t sec_func0,
                                   const char *arch) {
    /* ELF requires local symbols before global symbols. */
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < nfunc; i++) {
            IPCore *core = &g_cf.cores[fsec[i].core];
            bool local = core->is_static || core->is_asm;
            if ((pass == 0) != local) continue;
            core_symbol_name(fsec[i].core, s_cur_name, sizeof(s_cur_name));
            uint32_t name = str_intern(&s_strtab, s_cur_name);
            uint8_t bind = core->weak ? STB_WEAK_ : (local ? STB_LOCAL_ : STB_GLOBAL_);
            s_core_sym[fsec[i].core] = sym_add(name, (uint16_t)(sec_func0 + i), 0, fsec[i].size,
                                              bind, STT_FUNC, (uint8_t)core->visibility);
        }
        for (uint32_t i = 0; i < g_cf.global_count; i++) {
            GlobalVar *var = &g_cf.globals[i];
            if (var->replacement) continue;
            bool local = var->is_static;
            if ((pass == 0) != local) continue;
            if (s_global_rec[i] < 0) continue;
            Grec *rec = &s_grecs[s_global_rec[i]];
            if (var->thread_local)
                cf_die(0, "%s ELF32 object: thread-local '%s' is not implemented yet", arch, var->name);
            global_symbol_name(var, s_cur_name, sizeof(s_cur_name));
            uint32_t name = str_intern(&s_strtab, s_cur_name);
            uint8_t bind = var->weak ? STB_WEAK_ : (local ? STB_LOCAL_ : STB_GLOBAL_);
            rec->sym = sym_add(name, rec->shndx, rec->value, var->byte_size, bind,
                               STT_OBJECT, (uint8_t)var->visibility);
        }
    }
    uint32_t first_global = 0;
    for (uint32_t i = 0; i < s_sym_count; i++)
        if ((s_syms[i].info >> 4) != STB_LOCAL_) { first_global = i; break; }
    return first_global;
}
