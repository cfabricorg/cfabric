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
