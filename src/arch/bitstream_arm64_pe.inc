/* Windows ARM64 PE32+ images and COFF objects.
 *
 * ARM64 Windows uses the standard AAPCS64 instruction set with the Windows
 * stack/frame conventions selected by cf_target_windows() in the backend.
 * The MachObject built by macho_build_object() already carries every code and
 * data relocation, so this writer lays out PE sections, builds the import
 * directory (IAT/ILT), applies relocations to a fixed image base and emits a
 * COFF ARM64 relocatable object for -c. */
#include "util.h"

#define ARM_PE_MAX_IMPORTS 512u
#define ARM_PE_MAX_DLLS    16u
#define ARM_PE_SECTION     0x1000u
#define ARM_PE_FILE_ALIGN  0x200u
#define ARM_PE_HEADERS     0x400u
#define ARM_PE_BASE        0x140000000ULL

typedef struct {
    char name[CF_IDENT_SIZE];      /* exported spelling in the DLL */
    const char *dll;
    uint32_t sym;                  /* undefined MachObject symbol index */
    uint32_t stub_off;             /* .text offset */
    uint32_t iat_off;              /* .data offset */
    uint32_t ilt_off;              /* .rdata offset */
    uint32_t hint_off;             /* .rdata offset */
} ArmPeImport;

typedef struct {
    ArmPeImport imports[ARM_PE_MAX_IMPORTS];
    int32_t *sym_imp;              /* symbol -> import or -1 */
    uint32_t sym_count, count;
} ArmPeImports;

typedef struct {
    char name[CF_IDENT_SIZE];
    uint32_t sym;
} ArmPeExport;

static const char *arm_pe_base_name(const char *name) {
    /* A cross build on macOS decorates C symbols with a leading underscore. */
    if (name && name[0] == '_' && name[1] && name[1] != '_') return name + 1;
    return name;
}

static const char *arm_pe_export_name(const char *name, char *buf, size_t cap) {
    if (!strcmp(name, "stat")) return "_stat64";
    if (!strcmp(name, "fstat")) return "_fstat64";
    if (!strcmp(name, "mkdir")) return "_mkdir";
    if (!strcmp(name, "chmod")) return "_chmod";
    if (!strcmp(name, "unlink")) return "_unlink";
    if (!strcmp(name, "strdup")) return "_strdup";
    if (!strcmp(name, "strcasecmp")) return "_stricmp";
    if (!strcmp(name, "strncasecmp")) return "_strnicmp";
    if (!strcmp(name, "errno")) return "_errno";
    (void)buf; (void)cap;
    return name;
}

static const char *arm_pe_dll_name(const char *export_name) {
    if (!strcmp(export_name, "ExitProcess") ||
        !strcmp(export_name, "LoadLibraryA") ||
        !strcmp(export_name, "LoadLibraryW") ||
        !strcmp(export_name, "GetProcAddress") ||
        !strcmp(export_name, "GetCommandLineA") ||
        !strcmp(export_name, "GetStdHandle") ||
        !strcmp(export_name, "WriteFile") ||
        !strcmp(export_name, "Sleep"))
        return "kernel32.dll";
    if (cf_safe_getenv("CF_WIN_MSVCRT")) {
        if (!strcmp(export_name, "printf") || !strcmp(export_name, "puts") ||
            !strcmp(export_name, "putchar") || !strcmp(export_name, "getchar") ||
            !strcmp(export_name, "snprintf") || !strcmp(export_name, "sprintf") ||
            !strcmp(export_name, "vsnprintf") || !strcmp(export_name, "vsprintf") ||
            !strcmp(export_name, "vprintf") || !strcmp(export_name, "time") ||
            !strcmp(export_name, "clock") || !strcmp(export_name, "difftime") ||
            !strcmp(export_name, "mktime") || !strcmp(export_name, "localtime") ||
            !strcmp(export_name, "gmtime") || !strcmp(export_name, "strftime"))
            return "msvcrt.dll";
    }
    return "ucrtbase.dll";
}

static int arm_pe_find_import(const ArmPeImports *im, const char *name) {
    for (uint32_t i = 0; i < im->count; i++)
        if (!strcmp(im->imports[i].name, name)) return (int)i;
    return -1;
}

static uint32_t arm_pe_add_import(ArmPeImports *im, const char *source, uint32_t sym) {
    const char *base = arm_pe_base_name(source);
    char export_buf[CF_IDENT_SIZE];
    const char *name = arm_pe_export_name(base, export_buf, sizeof(export_buf));
    int existing = arm_pe_find_import(im, name);
    if (existing >= 0) {
        if (sym < im->sym_count) im->sym_imp[sym] = existing;
        return (uint32_t)existing;
    }
    if (im->count >= ARM_PE_MAX_IMPORTS) cf_die(0, "too many Windows ARM64 imports");
    uint32_t id = im->count++;
    ArmPeImport *e = &im->imports[id];
    memset(e, 0, sizeof(*e));
    snprintf(e->name, sizeof(e->name), "%s", name);
    e->dll = arm_pe_dll_name(name);
    e->sym = sym;
    if (sym < im->sym_count) im->sym_imp[sym] = (int32_t)id;
    return id;
}

static void arm_pe_put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void arm_pe_put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void arm_pe_put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static uint32_t arm_pe_align(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }

static void arm_pe_section_header(uint8_t *p, const char *name, uint32_t vsize,
                                  uint32_t rva, uint32_t raw_size, uint32_t raw_off,
                                  uint32_t characteristics) {
    memset(p, 0, 40);
    size_t n = strlen(name);
    memcpy(p, name, n > 8 ? 8 : n);
    arm_pe_put32(p + 8, vsize);
    arm_pe_put32(p + 12, rva);
    arm_pe_put32(p + 16, raw_size);
    arm_pe_put32(p + 20, raw_off);
    arm_pe_put32(p + 36, characteristics);
}

static void arm_pe_padded(FILE *f, const uint8_t *data, uint32_t size, uint32_t raw_size) {
    if (size && fwrite(data, 1, size, f) != size)
        cf_die(0, "short write to Windows ARM64 image");
    cf_write_zeros(f, raw_size - size);
}

static int arm_pe_compare_rva(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static int arm_pe_export_cmp(const void *a, const void *b) {
    return strcmp(((const ArmPeExport *)a)->name, ((const ArmPeExport *)b)->name);
}

/* Write a PE32+ image from a finished MachObject. */
static int arm_pe_write_object(MachObject *obj, const char *path, bool dll) {
    if (obj->sections[M_TLV].header.size) {
        fprintf(stderr, "cfabric: thread-local descriptors are not supported in Windows ARM64 images\n");
        return 1;
    }
    bool has_tls = obj->sections[M_TLS].header.size != 0;
    if (obj->sections[M_TLS].header.nreloc) {
        fprintf(stderr, "cfabric: pointer initializers in Windows ARM64 TLS are not supported\n");
        return 1;
    }
    if (dll && has_tls) {
        fprintf(stderr, "cfabric: Windows ARM64 DLL TLS is not supported yet\n");
        return 1;
    }
    uint32_t syms = obj->symbol_count;
    ArmPeImports pi;
    memset(&pi, 0, sizeof(pi));
    pi.sym_count = syms;
    pi.sym_imp = malloc((syms ? syms : 1) * sizeof(*pi.sym_imp));
    if (!pi.sym_imp) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < syms; i++) pi.sym_imp[i] = -1;

    /* Find imports referenced by relocations. */
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        MachSection *sec = &obj->sections[si];
        for (uint32_t ri = 0; ri < sec->header.nreloc; ri++) {
            struct relocation_info r = sec->relocs[ri];
            if (r.r_type == ARM64_RELOC_ADDEND) continue;
            if (ri + 1 < sec->header.nreloc && sec->relocs[ri + 1].r_type == ARM64_RELOC_ADDEND) ri++;
            if (!r.r_extern || r.r_symbolnum >= syms) continue;
            if (!mx_sym_import(obj, (uint32_t)r.r_symbolnum)) continue;
            const char *name = mx_sym_name(obj, (uint32_t)r.r_symbolnum);
            if (!name) continue;
            arm_pe_add_import(&pi, name, (uint32_t)r.r_symbolnum);
        }
    }
    int exit_idx = -1;
    if (!dll) {
        exit_idx = (int)arm_pe_add_import(&pi, "ExitProcess", UINT32_MAX);
    }

    /* Collect DLL names in first-use order. */
    const char *dll_names[ARM_PE_MAX_DLLS] = {0};
    uint32_t dll_count = 0;
    for (uint32_t i = 0; i < pi.count; i++) {
        bool seen = false;
        for (uint32_t d = 0; d < dll_count; d++)
            if (!strcmp(dll_names[d], pi.imports[i].dll)) seen = true;
        if (!seen) {
            if (dll_count >= ARM_PE_MAX_DLLS) cf_die(0, "too many DLLs in Windows ARM64 image");
            dll_names[dll_count++] = pi.imports[i].dll;
        }
    }

    /* Export list for DLLs. */
    ArmPeExport *exports = NULL;
    uint32_t nexp = 0;
    if (dll) {
        exports = calloc((syms ? syms : 1) + 1, sizeof(*exports));
        if (!exports) cf_die(0, "cannot allocate Windows exports");
        for (uint32_t i = 0; i < syms; i++) {
            const struct nlist_64 *sym = &obj->symbols[i];
            if (!sym->n_sect || !(sym->n_type & N_EXT) || (sym->n_type & N_PEXT)) continue;
            const char *raw = mx_sym_name(obj, i);
            if (!raw) continue;
            const char *name = arm_pe_base_name(raw);
            if (strstr(name, "__cf_") || !strncmp(name, "lcf_", 4)) continue;
            bool dup = false;
            for (uint32_t j = 0; j < nexp; j++)
                if (!strcmp(exports[j].name, name)) dup = true;
            if (dup) continue;
            snprintf(exports[nexp].name, sizeof(exports[nexp].name), "%s", name);
            exports[nexp].sym = i;
            nexp++;
        }
        qsort(exports, nexp, sizeof(*exports), arm_pe_export_cmp);
    }

    /* ---- .text size ---------------------------------------------------- */
    uint32_t code_size = arm_pe_align((uint32_t)obj->sections[M_TEXT].header.size, 16u);
    uint32_t thunk_off = code_size;
    uint32_t thunk_size = pi.count * 12u;
    uint32_t entry_off = arm_pe_align(thunk_off + thunk_size, 16u);
    uint32_t entry_size = 32u;
    uint32_t text_size = arm_pe_align(entry_off + entry_size, 16u);

    /* ---- .rdata layout -------------------------------------------------- */
    uint32_t rdata_off = 0;
    uint32_t const_off = 0;
    uint32_t const_size = (uint32_t)obj->sections[M_CONST].header.size;
    rdata_off = arm_pe_align(const_size, 4u);

    uint32_t dll_name_off[ARM_PE_MAX_DLLS] = {0};
    for (uint32_t d = 0; d < dll_count; d++) {
        dll_name_off[d] = rdata_off;
        rdata_off += (uint32_t)strlen(dll_names[d]) + 1u;
        rdata_off = arm_pe_align(rdata_off, 4u);
    }
    for (uint32_t i = 0; i < pi.count; i++) {
        pi.imports[i].hint_off = rdata_off;
        rdata_off += 2u + (uint32_t)strlen(pi.imports[i].name) + 1u;
        rdata_off = arm_pe_align(rdata_off, 2u);
    }
    rdata_off = arm_pe_align(rdata_off, 8u);
    for (uint32_t d = 0; d < dll_count; d++) {
        uint32_t first = UINT32_MAX, count = 0;
        for (uint32_t i = 0; i < pi.count; i++) {
            if (strcmp(pi.imports[i].dll, dll_names[d])) continue;
            if (first == UINT32_MAX) first = i;
            pi.imports[i].ilt_off = rdata_off + count * 8u;
            count++;
        }
        rdata_off += (count + 1u) * 8u;
        rdata_off = arm_pe_align(rdata_off, 8u);
    }
    uint32_t desc_off = rdata_off;
    rdata_off += (dll_count + 1u) * 20u;
    rdata_off = arm_pe_align(rdata_off, 4u);

    uint32_t exp_off = 0, exp_size = 0, eat_off = 0, enpt_off = 0, eot_off = 0;
    uint32_t module_name_off = 0;
    uint32_t *ename_off = NULL;
    const char *module_name = strrchr(path, '/');
    module_name = module_name ? module_name + 1 : path;
    if (dll && nexp) {
        exp_off = rdata_off;
        rdata_off += 40u;
        eat_off = rdata_off;
        rdata_off += nexp * 4u;
        enpt_off = rdata_off;
        rdata_off += nexp * 4u;
        eot_off = rdata_off;
        rdata_off += nexp * 2u;
        rdata_off = arm_pe_align(rdata_off, 4u);
        module_name_off = rdata_off;
        rdata_off += (uint32_t)strlen(module_name) + 1u;
        rdata_off = arm_pe_align(rdata_off, 4u);
        ename_off = calloc(nexp ? nexp : 1, sizeof(*ename_off));
        if (!ename_off) cf_die(0, "cannot allocate export names");
        for (uint32_t i = 0; i < nexp; i++) {
            ename_off[i] = rdata_off;
            rdata_off += (uint32_t)strlen(exports[i].name) + 1u;
            rdata_off = arm_pe_align(rdata_off, 2u);
        }
        exp_size = rdata_off - exp_off;
    }
    uint32_t rdata_size = arm_pe_align(rdata_off, 4u);

    /* ---- .data layout: globals, bss, IAT ------------------------------- */
    uint32_t data_size = (uint32_t)obj->sections[M_DATA].header.size;
    uint32_t bss_size = (uint32_t)obj->sections[M_BSS].header.size;
    uint32_t bss_off = arm_pe_align(data_size, 16u);
    uint32_t data_off = arm_pe_align(bss_off + bss_size, 8u);
    for (uint32_t d = 0; d < dll_count; d++) {
        uint32_t count = 0;
        for (uint32_t i = 0; i < pi.count; i++) {
            if (strcmp(pi.imports[i].dll, dll_names[d])) continue;
            pi.imports[i].iat_off = data_off + count * 8u;
            count++;
        }
        data_off += (count + 1u) * 8u;
        data_off = arm_pe_align(data_off, 8u);
    }
    uint32_t data_total = arm_pe_align(data_off, 16u);

    uint32_t tls_src_size = has_tls ? (uint32_t)obj->sections[M_TLS].header.size : 0u;
    uint32_t tls_raw_size = has_tls ? arm_pe_align(tls_src_size, 16u) : 0u;
    uint32_t tls_index_off = tls_raw_size;
    uint32_t tls_dir_off = arm_pe_align(tls_raw_size + 4u, 8u);
    uint32_t tls_size = has_tls ? arm_pe_align(tls_dir_off + 40u, 16u) : 0u;

    /* ---- Base relocations for absolute data pointers -------------------- */
    uint8_t *reloc_buf = NULL;
    uint32_t reloc_size = 0;

    /* ---- Section RVAs and VAs ------------------------------------------ */
    uint32_t text_rva = ARM_PE_SECTION;
    uint32_t rdata_rva = arm_pe_align(text_rva + text_size, ARM_PE_SECTION);
    uint32_t data_rva = arm_pe_align(rdata_rva + rdata_size, ARM_PE_SECTION);
    uint32_t tls_rva = has_tls ? arm_pe_align(data_rva + data_total, ARM_PE_SECTION) : 0u;
    if (dll && obj->sections[M_DATA].header.nreloc) {
        MachSection *sec = &obj->sections[M_DATA];
        uint32_t *sites = calloc(sec->header.nreloc, sizeof(*sites));
        if (!sites) cf_die(0, "cannot allocate ARM64 relocation sites");
        uint32_t count = 0;
        for (uint32_t i = 0; i < sec->header.nreloc; i++) {
            struct relocation_info r = sec->relocs[i];
            if (r.r_type != ARM64_RELOC_UNSIGNED) continue;
            uint32_t off = (uint32_t)r.r_address;
            if (off > data_size || data_size - off < 8)
                cf_die(0, "ARM64 base relocation outside data");
            sites[count++] = data_rva + off;
        }
        qsort(sites, count, sizeof(*sites), arm_pe_compare_rva);
        /* At most one page header, DIR64 entry and padding per site. */
        if (count > UINT32_MAX / 12) cf_die(0, "too many ARM64 base relocations");
        reloc_buf = calloc(count ? count : 1, 12);
        if (!reloc_buf) cf_die(0, "cannot allocate ARM64 base relocations");
        for (uint32_t i = 0; i < count;) {
            uint32_t page = sites[i] & ~4095u;
            uint32_t start = reloc_size;
            arm_pe_put32(reloc_buf + start, page);
            reloc_size += 8;
            do {
                arm_pe_put16(reloc_buf + reloc_size, 0xa000u | (sites[i++] & 4095u));
                reloc_size += 2;
            } while (i < count && (sites[i] & ~4095u) == page);
            reloc_size = arm_pe_align(reloc_size, 4);
            arm_pe_put32(reloc_buf + start + 4, reloc_size - start);
        }
        free(sites);
    }
    uint32_t reloc_rva = arm_pe_align(has_tls ? tls_rva + tls_size : data_rva + data_total,
                                      ARM_PE_SECTION);
    uint32_t image_end = has_tls ? tls_rva + tls_size : data_rva + data_total;
    uint32_t image_size = reloc_size ? arm_pe_align(reloc_rva + reloc_size, ARM_PE_SECTION)
                                     : arm_pe_align(image_end, ARM_PE_SECTION);
    uint64_t text_va = ARM_PE_BASE + text_rva;
    uint64_t rdata_va = ARM_PE_BASE + rdata_rva;
    uint64_t data_va = ARM_PE_BASE + data_rva;

    uint64_t sec_addr[M_SECTION_COUNT] = {0};
    sec_addr[M_TEXT] = text_va;
    sec_addr[M_CONST] = rdata_va + const_off;
    sec_addr[M_DATA] = data_va;
    sec_addr[M_BSS] = data_va + bss_off;

    uint8_t *text = calloc(1, text_size ? text_size : 1);
    uint8_t *rdata = calloc(1, rdata_size ? rdata_size : 1);
    uint8_t *data = calloc(1, data_total ? data_total : 1);
    uint8_t *tls = has_tls ? calloc(1, tls_size ? tls_size : 1) : NULL;
    if (!text || !rdata || !data || (has_tls && !tls))
        cf_die(0, "cannot allocate Windows ARM64 sections");

    /* ---- Copy code/strings/globals ------------------------------------- */
    cf_fabric_write_enable();
    memcpy(text, obj->sections[M_TEXT].contents, obj->sections[M_TEXT].header.size);
    cf_fabric_exec_enable();
    if (const_size) memcpy(rdata + const_off, obj->sections[M_CONST].contents, const_size);
    if (data_size) memcpy(data, obj->sections[M_DATA].contents, data_size);
    if (has_tls) {
        if (tls_src_size && obj->sections[M_TLS].contents)
            memcpy(tls, obj->sections[M_TLS].contents, tls_src_size);
        arm_pe_put32(tls + tls_index_off, 0);
        arm_pe_put64(tls + tls_dir_off + 0, ARM_PE_BASE + tls_rva);
        arm_pe_put64(tls + tls_dir_off + 8, ARM_PE_BASE + tls_rva + tls_src_size);
        arm_pe_put64(tls + tls_dir_off + 16, ARM_PE_BASE + tls_rva + tls_index_off);
        arm_pe_put64(tls + tls_dir_off + 24, 0);
        arm_pe_put32(tls + tls_dir_off + 32, 0);
        arm_pe_put32(tls + tls_dir_off + 36, 0x00500000u);
    }

    /* ---- Import stubs --------------------------------------------------- */
    for (uint32_t i = 0; i < pi.count; i++) {
        pi.imports[i].stub_off = thunk_off + i * 12u;
        uint64_t slot_va = data_va + pi.imports[i].iat_off;
        uint64_t stub_va = text_va + pi.imports[i].stub_off;
        uint8_t *p = text + pi.imports[i].stub_off;
        mx_put32(p, 0x90000000u | 16u); /* adrp x16 */
        mx_put32(p + 4, 0xF9400210u | (uint32_t)(((slot_va & 0xfffu) >> 3) << 10));
        mx_put32(p + 8, 0xD61F0200u); /* br x16 */
        mx_patch_adrp(p, (slot_va & ~0xfffULL) - (stub_va & ~0xfffULL));
    }

    /* ---- Apply relocations --------------------------------------------- */
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        MachSection *sec = &obj->sections[si];
        if (si == M_BSS || si == M_TLV || si == M_TLS) continue;
        if (si > M_DATA && si != M_CONST) continue;
        uint8_t *base_buf = si == M_TEXT ? text :
                            si == M_CONST ? rdata + const_off : data;
        uint64_t base_va = sec_addr[si];
        for (uint32_t ri = 0; ri < sec->header.nreloc; ri++) {
            struct relocation_info r = sec->relocs[ri];
            if (r.r_type == ARM64_RELOC_ADDEND) continue;
            int64_t addend = 0;
            if (ri + 1 < sec->header.nreloc && sec->relocs[ri + 1].r_type == ARM64_RELOC_ADDEND) {
                addend = (int32_t)((uint32_t)sec->relocs[ri + 1].r_symbolnum << 8) >> 8;
                ri++;
            }
            uint32_t addr = (uint32_t)r.r_address;
            uint8_t *loc = base_buf + addr;
            uint64_t P = base_va + addr;
            bool have_sym = r.r_extern != 0;
            uint32_t key = have_sym ? (uint32_t)r.r_symbolnum : 0;
            bool imp = have_sym && key < syms && mx_sym_import(obj, key);
            int32_t imp_idx = imp && pi.sym_imp[key] >= 0 ? pi.sym_imp[key] : -1;
            uint64_t S = 0;
            if (have_sym && !imp) S = mx_sym_value(obj, key, sec_addr);
            else if (!have_sym) {
                if (!r.r_symbolnum || r.r_symbolnum > M_SECTION_COUNT) {
                    fprintf(stderr, "cfabric: bad local ARM64 PE relocation\n");
                    goto fail;
                }
                S = sec_addr[r.r_symbolnum - 1];
            }
            switch (r.r_type) {
            case CF_ARM64_RELOC_PE_TLS_OFFSET: {
                if (!have_sym || key >= syms || obj->symbols[key].n_sect != M_TLS + 1) {
                    fprintf(stderr, "cfabric: invalid Windows ARM64 TLS symbol\n");
                    goto fail;
                }
                /* Replace the reserved pair with movz/movk w16, using the
                 * symbol's final offset after merging all TLS sections. */
                uint32_t off = (uint32_t)obj->symbols[key].n_value;
                arm_pe_put32(loc, 0x52800010u | ((off & 0xffffu) << 5));
                arm_pe_put32(loc + 4, 0x72A00010u | ((off >> 16) << 5));
                break;
            }
            case ARM64_RELOC_UNSIGNED: {
                uint64_t field = 0;
                if (!imp) memcpy(&field, loc, 8);
                if (imp) {
                    fprintf(stderr, "cfabric: imported data pointer in ARM64 PE is not supported\n");
                    goto fail;
                }
                uint64_t val = S + field + (uint64_t)addend;
                mx_put64(loc, val);
                break;
            }
            case ARM64_RELOC_BRANCH26: {
                uint64_t target;
                if (imp) {
                    if (imp_idx < 0) { fprintf(stderr, "cfabric: missing ARM64 PE import stub\n"); goto fail; }
                    target = text_va + pi.imports[imp_idx].stub_off;
                } else target = S + (uint64_t)addend;
                int64_t delta = (int64_t)target - (int64_t)P;
                if (delta & 3) { fprintf(stderr, "cfabric: unaligned ARM64 PE branch\n"); goto fail; }
                uint32_t insn;
                memcpy(&insn, loc, 4);
                insn = (insn & 0xfc000000u) | ((uint32_t)(delta >> 2) & 0x03ffffffu);
                memcpy(loc, &insn, 4);
                break;
            }
            case ARM64_RELOC_PAGE21:
            case ARM64_RELOC_GOT_LOAD_PAGE21: {
                uint64_t target;
                if (r.r_type == ARM64_RELOC_GOT_LOAD_PAGE21 && imp) {
                    if (imp_idx < 0) { fprintf(stderr, "cfabric: missing ARM64 PE import GOT\n"); goto fail; }
                    target = data_va + pi.imports[imp_idx].iat_off;
                } else {
                    if (r.r_type == ARM64_RELOC_GOT_LOAD_PAGE21) {
                        /* Defined symbol GOT load -> direct adrp/add pair. */
                        uint32_t ldr;
                        memcpy(&ldr, loc + 4, 4);
                        uint32_t rd = ldr & 31u;
                        uint32_t add = 0x91000000u | (rd << 5) | rd;
                        memcpy(loc + 4, &add, 4);
                    }
                    target = S + (uint64_t)addend;
                }
                mx_patch_adrp(loc, (target & ~0xfffULL) - (P & ~0xfffULL));
                break;
            }
            case ARM64_RELOC_PAGEOFF12:
            case ARM64_RELOC_GOT_LOAD_PAGEOFF12: {
                uint64_t target;
                if (r.r_type == ARM64_RELOC_GOT_LOAD_PAGEOFF12 && imp) {
                    if (imp_idx < 0) { fprintf(stderr, "cfabric: missing ARM64 PE import GOT\n"); goto fail; }
                    target = data_va + pi.imports[imp_idx].iat_off;
                } else target = S + (uint64_t)addend;
                mx_patch_lo12(loc, (uint32_t)(target & 0xfffu));
                break;
            }
            default:
                fprintf(stderr, "cfabric: unsupported ARM64 PE relocation type %u\n", r.r_type);
                goto fail;
            }
        }
    }

    /* ---- Entry stub ----------------------------------------------------- */
    {
        uint8_t *p = text + entry_off;
        uint32_t w = 0;
        if (dll) {
            if (g_cf.init_core_id >= 0) {
                mx_put32(p + w++ * 4u, 0x7100043Fu); /* cmp w1, #1 */
                mx_put32(p + w++ * 4u, 0x54000081u); /* b.ne success */
                mx_put32(p + w++ * 4u, 0xF81F0FFEu); /* str x30, [sp, #-16]! */
                uint64_t init_va = text_va + g_cf.cores[g_cf.init_core_id].jit_offset;
                int64_t d = (int64_t)init_va - (int64_t)(text_va + entry_off + w * 4u);
                mx_put32(p + w * 4u, 0x94000000u | ((uint32_t)(d >> 2) & 0x03ffffffu));
                w++;
                mx_put32(p + w++ * 4u, 0xF84107FEu); /* ldr x30, [sp], #16 */
            }
            mx_put32(p + w * 4u, 0x52800020u); w++; /* mov w0, #1 */
            mx_put32(p + w * 4u, 0xD65F03C0u); w++; /* ret */
        } else {
            if (g_cf.init_core_id >= 0) {
                uint64_t init_va = text_va + g_cf.cores[g_cf.init_core_id].jit_offset;
                int64_t d = (int64_t)init_va - (int64_t)(text_va + entry_off + w * 4u);
                mx_put32(p + w * 4u, 0x94000000u | ((uint32_t)(d >> 2) & 0x03ffffffu));
                w++;
            }
            mx_put32(p + w * 4u, 0xD2800000u); w++; /* mov x0, #0 */
            mx_put32(p + w * 4u, 0xD2800001u); w++; /* mov x1, #0 */
            int main_id = mx_find_sym(obj, "_main", true);
            if (main_id < 0) main_id = mx_find_sym(obj, "main", true);
            if (main_id < 0) { fprintf(stderr, "cfabric: --exe requires main()\n"); goto fail; }
            uint64_t main_va = mx_sym_value(obj, (uint32_t)main_id, sec_addr);
            int64_t dm = (int64_t)main_va - (int64_t)(text_va + entry_off + w * 4u);
            mx_put32(p + w * 4u, 0x94000000u | ((uint32_t)(dm >> 2) & 0x03ffffffu)); w++;
            uint64_t exit_va = text_va + pi.imports[exit_idx].stub_off;
            int64_t de = (int64_t)exit_va - (int64_t)(text_va + entry_off + w * 4u);
            mx_put32(p + w * 4u, 0x94000000u | ((uint32_t)(de >> 2) & 0x03ffffffu)); w++;
            mx_put32(p + w * 4u, 0xD4200000u); w++; /* brk */
        }
    }

    /* ---- Fill .rdata import and export tables -------------------------- */
    for (uint32_t d = 0; d < dll_count; d++) {
        memcpy(rdata + dll_name_off[d], dll_names[d], strlen(dll_names[d]) + 1);
        uint32_t first = UINT32_MAX, count = 0;
        for (uint32_t i = 0; i < pi.count; i++) {
            if (strcmp(pi.imports[i].dll, dll_names[d])) continue;
            if (first == UINT32_MAX) first = i;
            count++;
            uint8_t *h = rdata + pi.imports[i].hint_off;
            h[0] = 0; h[1] = 0;
            memcpy(h + 2, pi.imports[i].name, strlen(pi.imports[i].name) + 1);
            uint64_t val = rdata_rva + pi.imports[i].hint_off;
            mx_put64(rdata + pi.imports[i].ilt_off, val);
            mx_put64(data + pi.imports[i].iat_off, val);
        }
        mx_put64(rdata + pi.imports[first].ilt_off + (uint64_t)count * 8u, 0);
        mx_put64(data + pi.imports[first].iat_off + (uint64_t)count * 8u, 0);
        uint8_t *desc = rdata + desc_off + d * 20u;
        arm_pe_put32(desc + 0, rdata_rva + pi.imports[first].ilt_off);
        arm_pe_put32(desc + 4, 0);
        arm_pe_put32(desc + 8, 0);
        arm_pe_put32(desc + 12, rdata_rva + dll_name_off[d]);
        arm_pe_put32(desc + 16, data_rva + pi.imports[first].iat_off);
    }
    if (dll && nexp) {
        memcpy(rdata + module_name_off, module_name, strlen(module_name) + 1);
        uint8_t *exp = rdata + exp_off;
        arm_pe_put32(exp + 0, 0);
        arm_pe_put32(exp + 4, 0);
        arm_pe_put32(exp + 8, 0);
        arm_pe_put32(exp + 12, rdata_rva + module_name_off);
        arm_pe_put32(exp + 16, 1);
        arm_pe_put32(exp + 20, nexp);
        arm_pe_put32(exp + 24, nexp);
        arm_pe_put32(exp + 28, rdata_rva + eat_off);
        arm_pe_put32(exp + 32, rdata_rva + enpt_off);
        arm_pe_put32(exp + 36, rdata_rva + eot_off);
        for (uint32_t i = 0; i < nexp; i++) {
            uint64_t val = mx_sym_value(obj, exports[i].sym, sec_addr);
            uint32_t rva = (uint32_t)(val - ARM_PE_BASE);
            arm_pe_put32(rdata + eat_off + i * 4u, rva);
            arm_pe_put32(rdata + enpt_off + i * 4u, rdata_rva + ename_off[i]);
            arm_pe_put16(rdata + eot_off + i * 2u, (uint16_t)i);
            memcpy(rdata + ename_off[i], exports[i].name, strlen(exports[i].name) + 1);
        }
    }
    /* ---- PE headers ----------------------------------------------------- */
    uint32_t text_raw = arm_pe_align(text_size, ARM_PE_FILE_ALIGN);
    uint32_t rdata_raw = arm_pe_align(rdata_size, ARM_PE_FILE_ALIGN);
    uint32_t data_raw = arm_pe_align(data_total, ARM_PE_FILE_ALIGN);
    uint32_t tls_raw = has_tls ? arm_pe_align(tls_size, ARM_PE_FILE_ALIGN) : 0u;
    uint32_t reloc_raw = reloc_size ? arm_pe_align(reloc_size, ARM_PE_FILE_ALIGN) : 0;
    uint32_t text_raw_off = ARM_PE_HEADERS;
    uint32_t rdata_raw_off = text_raw_off + text_raw;
    uint32_t data_raw_off = rdata_raw_off + rdata_raw;
    uint32_t tls_raw_off = data_raw_off + data_raw;
    uint32_t reloc_raw_off = tls_raw_off + tls_raw;

    uint8_t header[ARM_PE_HEADERS];
    memset(header, 0, sizeof(header));
    header[0] = 'M'; header[1] = 'Z';
    arm_pe_put32(header + 0x3C, 0x40);
    memcpy(header + 0x40, "PE\0\0", 4);
    uint8_t *coff = header + 0x44;
    arm_pe_put16(coff + 0, 0xAA64); /* IMAGE_FILE_MACHINE_ARM64 */
    arm_pe_put16(coff + 2, (uint16_t)(3 + (has_tls ? 1 : 0) + (reloc_size ? 1 : 0)));
    arm_pe_put16(coff + 16, 240);
    arm_pe_put16(coff + 18, dll ? 0x2022 : 0x0022);
    uint8_t *opt = coff + 20;
    arm_pe_put16(opt + 0, 0x20B);
    opt[2] = 1;
    arm_pe_put32(opt + 4, text_raw);
    arm_pe_put32(opt + 8, rdata_raw + data_raw + tls_raw + reloc_raw);
    arm_pe_put32(opt + 16, text_rva + entry_off);
    arm_pe_put32(opt + 20, text_rva);
    arm_pe_put64(opt + 24, ARM_PE_BASE);
    arm_pe_put32(opt + 32, ARM_PE_SECTION);
    arm_pe_put32(opt + 36, ARM_PE_FILE_ALIGN);
    arm_pe_put16(opt + 40, 6);
    arm_pe_put16(opt + 48, 6);
    arm_pe_put32(opt + 56, image_size);
    arm_pe_put32(opt + 60, ARM_PE_HEADERS);
    arm_pe_put16(opt + 68, 3);
    arm_pe_put16(opt + 70, 0);
    arm_pe_put64(opt + 72, 0x100000);
    arm_pe_put64(opt + 80, 0x1000);
    arm_pe_put64(opt + 88, 0x100000);
    arm_pe_put64(opt + 96, 0x1000);
    arm_pe_put32(opt + 108, 16);
    uint8_t *dirs = opt + 112;
    if (dll && nexp) {
        arm_pe_put32(dirs + 0, rdata_rva + exp_off);
        arm_pe_put32(dirs + 4, exp_size);
    }
    if (dll_count) {
        arm_pe_put32(dirs + 8, rdata_rva + desc_off);
        arm_pe_put32(dirs + 12, (dll_count + 1u) * 20u);
        arm_pe_put32(dirs + 8 + 12 * 8, data_rva);
        arm_pe_put32(dirs + 12 + 12 * 8, data_total);
    }
    if (has_tls) {
        arm_pe_put32(dirs + 9 * 8 + 0, tls_rva + tls_dir_off);
        arm_pe_put32(dirs + 9 * 8 + 4, 40);
    }
    if (reloc_size) {
        arm_pe_put32(dirs + 5 * 8, reloc_rva);
        arm_pe_put32(dirs + 5 * 8 + 4, reloc_size);
    }
    uint8_t *sec = opt + 240;
    unsigned secidx = 0;
    arm_pe_section_header(sec + 40u * secidx++, ".text", text_size, text_rva, text_raw, text_raw_off, 0x60000020);
    arm_pe_section_header(sec + 40u * secidx++, ".rdata", rdata_size, rdata_rva, rdata_raw, rdata_raw_off, 0x40000040);
    arm_pe_section_header(sec + 40u * secidx++, ".data", data_total, data_rva, data_raw, data_raw_off, 0xC0000040);
    if (has_tls)
        arm_pe_section_header(sec + 40u * secidx++, ".tls", tls_size, tls_rva, tls_raw, tls_raw_off, 0xC0000040);
    if (reloc_size)
        arm_pe_section_header(sec + 40u * secidx++, ".reloc", reloc_size, reloc_rva, reloc_raw,
                              reloc_raw_off, 0x42000040);

    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "cfabric: cannot create '%s'\n", path);
        goto fail;
    }
    if (fwrite(header, 1, sizeof(header), f) != sizeof(header))
        cf_die(0, "short write to '%s'", path);
    arm_pe_padded(f, text, text_size, text_raw);
    arm_pe_padded(f, rdata, rdata_size, rdata_raw);
    arm_pe_padded(f, data, data_total, data_raw);
    if (has_tls) arm_pe_padded(f, tls, tls_size, tls_raw);
    if (reloc_size) arm_pe_padded(f, reloc_buf, reloc_size, reloc_raw);
    if (fclose(f) != 0) cf_die(0, "cannot finish '%s'", path);
    free(text); free(rdata); free(data); free(tls);
    free(reloc_buf); free(pi.sym_imp); free(exports); free(ename_off);
    return 0;

fail:
    free(text); free(rdata); free(data); free(tls);
    free(reloc_buf); free(pi.sym_imp); free(exports); free(ename_off);
    return 1;
}

static int arm_pe_write_single(const char *path, bool dll) {
    MachObject obj;
    if (!macho_build_object(&obj)) {
        macho_free_object(&obj);
        return 1;
    }
    int rc = arm_pe_write_object(&obj, path, dll);
    macho_free_object(&obj);
    return rc;
}

int cf_pe_arm64_write(const char *path, bool linked) {
    if (linked) {
        fprintf(stderr, "cfabric: internal ARM64 linked PE writer misuse\n");
        return 1;
    }
    return arm_pe_write_single(path, false);
}

int cf_pe_arm64_write_dll(const char *path, bool linked) {
    if (linked) {
        fprintf(stderr, "cfabric: internal ARM64 linked PE DLL writer misuse\n");
        return 1;
    }
    return arm_pe_write_single(path, true);
}

int cf_arm64_link_pe_files(const char *const *paths, int count, const char *out_path,
                           bool shared) {
    MachObject acc;
    CfDwarf dbg;
    if (mx_merge_compile_files(paths, count, &acc, &dbg, false)) return 1;
    int rc = arm_pe_write_object(&acc, out_path, shared);
    if (g_cf.cli_flags & CLI_DEBUG) cf_dwarf_free(&dbg);
    mx_merge_free(&acc);
    return rc;
}

/* --- Windows ARM64 COFF relocatable objects ----------------------------- */
extern uint32_t cf_coff_arm64_write(const char *path);

uint32_t cf_coff_arm64_write(const char *path) {
    MachObject obj;
    if (!macho_build_object(&obj)) {
        macho_free_object(&obj);
        return 1;
    }
    uint32_t syms = obj.symbol_count;
    uint32_t secs = 4; /* .text .rdata .data .bss */
    uint32_t *old_to_new = malloc((syms ? syms : 1) * sizeof(*old_to_new));
    uint32_t section_sym[4] = {0};
    if (!old_to_new) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < syms; i++) old_to_new[i] = UINT32_MAX;

    /* Section data. */
    uint32_t sec_size[4] = {
        (uint32_t)obj.sections[M_TEXT].header.size,
        (uint32_t)obj.sections[M_CONST].header.size,
        (uint32_t)obj.sections[M_DATA].header.size,
        (uint32_t)obj.sections[M_BSS].header.size,
    };
    const char *sec_name[4] = {".text", ".rdata", ".data", ".bss"};
    const uint8_t *sec_data[4] = {
        obj.sections[M_TEXT].contents,
        obj.sections[M_CONST].contents,
        obj.sections[M_DATA].contents,
        NULL,
    };
    uint32_t chars[4] = {0x60500020, 0x40400040, 0xC0400040, 0xC0400080};

    /* Count locals and globals. Local symbols first: one section symbol per
     * section (with aux), then local labels; then external definitions and
     * undefined imports. */
    uint32_t nlocal = secs * 2u, nglobal = 0;
    for (uint32_t i = 0; i < syms; i++) {
        const struct nlist_64 *sym = &obj.symbols[i];
        bool ext = sym->n_sect ? ((sym->n_type & N_EXT) && !(sym->n_type & N_PEXT))
                               : ((sym->n_type & N_EXT) != 0);
        if (ext) nglobal++; else nlocal++;
    }
    uint32_t nsym_entries = nlocal + nglobal;
    uint32_t next_local = secs * 2u, next_global = nlocal;
    for (uint32_t i = 0; i < secs; i++) section_sym[i] = i * 2u;
    for (uint32_t i = 0; i < syms; i++) {
        const struct nlist_64 *sym = &obj.symbols[i];
        bool ext = sym->n_sect ? ((sym->n_type & N_EXT) && !(sym->n_type & N_PEXT))
                               : ((sym->n_type & N_EXT) != 0);
        old_to_new[i] = ext ? next_global++ : next_local++;
    }

    /* Relocations per section (COFF ARM64 types). */
    typedef struct { uint32_t off, sym; uint16_t type; } ArmCoffRel;
    ArmCoffRel *rels[4] = {0};
    uint32_t nrel[4] = {0}, relcap[4] = {0};
    const unsigned sec_map[M_SECTION_COUNT] = {
        [M_TEXT] = 0, [M_CONST] = 1, [M_DATA] = 2, [M_BSS] = 3,
    };
    for (unsigned si = 0; si < M_SECTION_COUNT; si++) {
        if (si == M_TLV || si == M_TLS) continue;
        MachSection *sec = &obj.sections[si];
        uint32_t out_sec = sec_map[si];
        for (uint32_t ri = 0; ri < sec->header.nreloc; ri++) {
            struct relocation_info r = sec->relocs[ri];
            if (r.r_type == ARM64_RELOC_ADDEND) continue;
            int64_t addend = 0;
            if (ri + 1 < sec->header.nreloc && sec->relocs[ri + 1].r_type == ARM64_RELOC_ADDEND) {
                addend = (int32_t)((uint32_t)sec->relocs[ri + 1].r_symbolnum << 8) >> 8;
                ri++;
            }
            uint32_t sym;
            if (r.r_extern) {
                if ((uint32_t)r.r_symbolnum >= syms) continue;
                sym = old_to_new[r.r_symbolnum];
            } else {
                if (!r.r_symbolnum || r.r_symbolnum > M_SECTION_COUNT) continue;
                unsigned mapped = sec_map[r.r_symbolnum - 1];
                /* section symbols are placed in section order: each is local
                 * and precedes its aux, so index is 2*mapped. */
                sym = 2u * mapped;
            }
            uint16_t type = 0;
            switch (r.r_type) {
            case ARM64_RELOC_UNSIGNED: type = 0x000E; break; /* ADDR64 */
            case ARM64_RELOC_BRANCH26: type = 0x0003; break; /* BRANCH26 */
            case ARM64_RELOC_PAGE21: type = 0x0004; break;  /* PAGEBASE_REL21 */
            case ARM64_RELOC_GOT_LOAD_PAGE21: type = 0x0004; break;
            case ARM64_RELOC_PAGEOFF12:
            case ARM64_RELOC_GOT_LOAD_PAGEOFF12: {
                uint32_t insn = 0;
                if (sec_data[out_sec] && (uint32_t)r.r_address + 4 <= sec_size[out_sec])
                    memcpy(&insn, sec_data[out_sec] + r.r_address, 4);
                type = ((insn & 0x1f000000u) == 0x11000000u) ? 0x0006 : 0x0007; /* 12A / 12L */
                break;
            }
            default:
                continue;
            }
            if (nrel[out_sec] == relcap[out_sec]) {
                relcap[out_sec] = relcap[out_sec] ? relcap[out_sec] * 2u : 16u;
                rels[out_sec] = realloc(rels[out_sec], relcap[out_sec] * sizeof(**rels));
                if (!rels[out_sec]) cf_die(0, "cannot allocate ARM64 COFF relocations");
            }
            rels[out_sec][nrel[out_sec]++] = (ArmCoffRel){(uint32_t)r.r_address, sym, type};
            (void)addend;
        }
    }

    /* Build COFF string table. */
    uint8_t *strtab = NULL;
    size_t str_len = 4, str_cap = 0;
    str_cap = 256; strtab = calloc(1, str_cap);
    if (!strtab) cf_die(0, "out of memory");
    uint32_t *name_off = calloc((syms ? syms : 1) + 4, sizeof(*name_off));
    if (!name_off) cf_die(0, "out of memory");
    uint32_t *extra_name_off = calloc(4, sizeof(*extra_name_off));
    if (!extra_name_off) cf_die(0, "out of memory");
    (void)extra_name_off;
    for (uint32_t i = 0; i < syms; i++) {
        const char *nm = mx_sym_name(&obj, i);
        if (!nm) continue;
        if (old_to_new[i] == UINT32_MAX) continue;
        bool is_ext = false;
        (void)is_ext;
        const char *base = arm_pe_base_name(nm);
        size_t n = strlen(base);
        if (n <= 8) continue;
        if (str_len + n + 1 > str_cap) {
            while (str_len + n + 1 > str_cap) str_cap *= 2;
            strtab = realloc(strtab, str_cap);
            if (!strtab) cf_die(0, "out of memory");
            memset(strtab + str_len, 0, str_cap - str_len);
        }
        name_off[i] = (uint32_t)str_len;
        memcpy(strtab + str_len, base, n + 1);
        str_len += n + 1;
    }
    for (uint32_t i = 0; i < secs; i++) {
        /* standard section names are all <= 8 */
    }
    uint32_t strtab_size = (uint32_t)str_len;
    arm_pe_put32(strtab, strtab_size);

    /* Layout: file header(20) + section headers(40*4) + raw sections + relocs
     * + symbol table + string table. */
    uint32_t off = 20u + secs * 40u;
    uint32_t raw_off[4] = {0};
    for (uint32_t i = 0; i < secs; i++) {
        if (!sec_size[i]) continue;
        raw_off[i] = off;
        off = arm_pe_align(off + sec_size[i], 4u);
    }
    uint32_t rel_off[4] = {0};
    for (uint32_t i = 0; i < secs; i++) {
        if (!nrel[i]) continue;
        rel_off[i] = off;
        off += nrel[i] * 10u;
        if (nrel[i] > UINT16_MAX) off += 10u;
    }
    uint32_t symbol_off = arm_pe_align(off, 4u);
    uint32_t total = symbol_off + nsym_entries * 18u + strtab_size;
    uint8_t *file = calloc(1, total);
    if (!file) cf_die(0, "out of memory");

    /* File header. */
    arm_pe_put16(file, 0xAA64);
    arm_pe_put16(file + 2, (uint16_t)secs);
    arm_pe_put32(file + 8, symbol_off);
    arm_pe_put32(file + 12, nsym_entries);

    /* Section headers. */
    for (uint32_t i = 0; i < secs; i++) {
        uint8_t *p = file + 20u + i * 40u;
        memcpy(p, sec_name[i], strlen(sec_name[i]));
        arm_pe_put32(p + 16, sec_size[i]);
        arm_pe_put32(p + 20, raw_off[i]);
        arm_pe_put32(p + 24, rel_off[i]);
        arm_pe_put16(p + 32, nrel[i] > UINT16_MAX ? UINT16_MAX : (uint16_t)nrel[i]);
        arm_pe_put32(p + 36, chars[i]);
    }
    /* Section data. */
    for (uint32_t i = 0; i < secs; i++)
        if (sec_size[i] && sec_data[i]) memcpy(file + raw_off[i], sec_data[i], sec_size[i]);
    /* Relocations. */
    for (uint32_t i = 0; i < secs; i++) {
        if (!nrel[i]) continue;
        uint8_t *p = file + rel_off[i];
        for (uint32_t j = 0; j < nrel[i]; j++, p += 10) {
            arm_pe_put32(p, rels[i][j].off);
            arm_pe_put32(p + 4, rels[i][j].sym);
            arm_pe_put16(p + 8, rels[i][j].type);
        }
    }
    /* Symbols: locals first (section symbols with aux), then globals. */
    uint8_t *symtab = file + symbol_off;
    for (uint32_t i = 0; i < secs; i++) {
        uint8_t *p = symtab + (uint32_t)section_sym[i] * 18u;
        memcpy(p, sec_name[i], strlen(sec_name[i]));
        arm_pe_put16(p + 12, (uint16_t)(i + 1));
        p[16] = 3; /* IMAGE_SYM_CLASS_STATIC */
        p[17] = 1; /* one aux section entry */
        p += 18;
        memset(p, 0, 18);
        arm_pe_put32(p, sec_size[i]);
        arm_pe_put16(p + 4, nrel[i] > UINT16_MAX ? UINT16_MAX : (uint16_t)nrel[i]);
        arm_pe_put16(p + 12, (uint16_t)(i + 1));
    }
    for (uint32_t i = 0; i < syms; i++) {
        uint32_t id = old_to_new[i];
        if (id == UINT32_MAX) continue;
        const struct nlist_64 *sym = &obj.symbols[i];
        const char *nm = mx_sym_name(&obj, i);
        const char *base = arm_pe_base_name(nm ? nm : "");
        uint8_t *p = symtab + id * 18u;
        size_t n = strlen(base);
        if (n <= 8) memcpy(p, base, n);
        else {
            arm_pe_put32(p, 0);
            arm_pe_put32(p + 4, name_off[i]);
        }
        arm_pe_put32(p + 8, sym->n_value);
        arm_pe_put16(p + 12, sym->n_sect);
        bool fn = sym->n_sect == M_TEXT + 1;
        arm_pe_put16(p + 14, fn ? 0x20 : 0);
        p[16] = (sym->n_sect && !(sym->n_type & N_EXT)) ? 3 : 2; /* static / external */
        p[17] = 0;
    }
    memcpy(file + symbol_off + nsym_entries * 18u, strtab, strtab_size);

    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create '%s'\n", path);
        goto fail;
    }
    bool ok = fwrite(file, 1, total, out) == total && fclose(out) == 0;
    if (!ok) fprintf(stderr, "cfabric: short write to '%s'\n", path);
    free(file);
    free(rels[0]); free(rels[1]); free(rels[2]); free(rels[3]);
    free(old_to_new); free(strtab); free(name_off); free(extra_name_off);
    macho_free_object(&obj);
    return ok ? 0u : 1u;
fail:
    free(file);
    free(rels[0]); free(rels[1]); free(rels[2]); free(rels[3]);
    free(old_to_new); free(strtab); free(name_off); free(extra_name_off);
    macho_free_object(&obj);
    return 1u;
}
