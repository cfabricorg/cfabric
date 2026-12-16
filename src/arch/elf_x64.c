/* Self-contained x86-64 Linux ELF64 executable writer (ET_EXEC). */
#include "cfabric_ir.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EX_BASE   0x400000ULL
#define EX_PAGE   0x1000u
#define EX_MAX_IMPORTS 512u

typedef struct {
    char name[CF_IDENT_SIZE];
    uint32_t thunk_off, got_off;
} ExImport;

static ExImport s_ex_imports[EX_MAX_IMPORTS];
static uint32_t s_ex_import_count;
static uint64_t s_ex_code_va;

static uint32_t ex_align(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
static void ex_put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void ex_put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void ex_put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static int ex_find_import(const char *name) {
    for (uint32_t i = 0; i < s_ex_import_count; i++)
        if (!strcmp(s_ex_imports[i].name, name)) return (int)i;
    return -1;
}

static uint64_t ex_import_va(const char *name) {
    int i = ex_find_import(name);
    if (i < 0) cf_die(0, "ELF image: no import for '%s'", name);
    return s_ex_code_va + s_ex_imports[i].thunk_off;
}

static uint32_t ex_add_import(const char *name) {
    int existing = ex_find_import(name);
    if (existing >= 0) return (uint32_t)existing;
    if (s_ex_import_count >= EX_MAX_IMPORTS) cf_die(0, "too many ELF imports");
    snprintf(s_ex_imports[s_ex_import_count].name, CF_IDENT_SIZE, "%s", name);
    return s_ex_import_count++;
}

static void ex_phdr(uint8_t *p, uint32_t type, uint32_t flags, uint64_t off,
                    uint64_t vaddr, uint64_t filesz, uint64_t memsz, uint64_t align) {
    memset(p, 0, 56);
    ex_put32(p + 0, type); ex_put32(p + 4, flags);
    ex_put64(p + 8, off); ex_put64(p + 16, vaddr); ex_put64(p + 24, vaddr);
    ex_put64(p + 32, filesz); ex_put64(p + 40, memsz); ex_put64(p + 48, align);
}

int cf_x64_write_elf_executable(const char *path) {
    if (g_cf.main_core_id < 0) {
        fprintf(stderr, "cfabric: --exe requires main()\n");
        return 1;
    }
    memset(s_ex_imports, 0, sizeof(s_ex_imports));
    s_ex_import_count = 0;
    for (uint32_t i = 0; ; i++) {
        const char *name = cf_x64_import_name(i);
        if (!name) break;
        ex_add_import(name);
    }
    ex_add_import("__libc_start_main");
    uint32_t nimports = s_ex_import_count;
    bool has_init = g_cf.init_core_id >= 0;

    uint32_t code_size = g_cf.jit_len;
    uint32_t entry_rel = ex_align(code_size, 16);
    uint32_t entry_size = 80u;
    uint32_t thunks_rel = ex_align(entry_rel + entry_size, 16);
    uint32_t thunk_size = nimports * 6u;
    uint32_t text_sec_end = thunks_rel + thunk_size;
    uint32_t const_size = g_cf.str_used;

    const char *interp = "/lib64/ld-linux-x86-64.so.2";
    uint32_t interp_size = (uint32_t)strlen(interp) + 1;
    uint32_t hdr_size = 64u + 5u * 56u;
    uint32_t interp_off = hdr_size;
    uint32_t text_off = ex_align(interp_off + interp_size, 16);
    uint64_t text_va = EX_BASE + text_off;
    uint64_t code_va = text_va;
    uint64_t entry_va = code_va + entry_rel;
    uint64_t thunks_va = code_va + thunks_rel;
    uint32_t const_off = ex_align(text_off + text_sec_end, 16);
    uint64_t const_va = EX_BASE + const_off;

    /* Dynamic strings, symbols, hash and relocations. */
    size_t dynstr_cap = 64 + (size_t)nimports * (CF_IDENT_SIZE + 4);
    uint8_t *dynstr = calloc(1, dynstr_cap);
    uint32_t *name_off = calloc(nimports ? nimports : 1, sizeof(*name_off));
    if (!dynstr || !name_off) cf_die(0, "out of memory");
    uint32_t dynstr_len = 1; /* leading NUL */
    uint32_t needed_off = dynstr_len;
    memcpy(dynstr + dynstr_len, "libc.so.6", 10);
    dynstr_len += 10;
    for (uint32_t i = 0; i < nimports; i++) {
        name_off[i] = dynstr_len;
        size_t n = strlen(s_ex_imports[i].name) + 1;
        if (dynstr_len + n > dynstr_cap) cf_die(0, "ELF string table overflow");
        memcpy(dynstr + dynstr_len, s_ex_imports[i].name, n);
        dynstr_len += (uint32_t)n;
    }
    uint32_t dynstr_off = ex_align(const_off + const_size, 8);
    uint32_t dynsym_off = ex_align(dynstr_off + dynstr_len, 8);
    uint32_t nsyms = nimports + 1;
    uint32_t dynsym_size = nsyms * 24u;
    uint32_t nbucket = nimports ? nimports : 1;
    uint32_t hash_off = ex_align(dynsym_off + dynsym_size, 8);
    uint32_t hash_size = 8u + nbucket * 4u + nsyms * 4u;
    uint32_t rela_off = ex_align(hash_off + hash_size, 8);
    uint32_t rela_size = nimports * 24u;
    uint32_t rx_end = ex_align(rela_off + rela_size, 16);

    uint32_t data_off_file = ex_align(rx_end, EX_PAGE);
    uint32_t got_size = nimports * 8u;
    uint32_t data_rel = ex_align(got_size, 8);
    uint32_t data_size = g_cf.data_used;
    uint32_t dynamic_rel = ex_align(data_rel + data_size, 8);
    uint32_t dynamic_size = 10u * 16u;
    uint32_t rw_file_size = dynamic_rel + dynamic_size;
    uint32_t rw_memsz = ex_align(rw_file_size, EX_PAGE);
    uint64_t rw_va = EX_BASE + data_off_file;
    uint64_t got_va = rw_va;
    uint64_t globals_va = rw_va + data_rel;
    uint64_t dynamic_va = rw_va + dynamic_rel;
    uint64_t dynstr_va = EX_BASE + dynstr_off;
    uint64_t dynsym_va = EX_BASE + dynsym_off;
    uint64_t hash_va = EX_BASE + hash_off;
    uint64_t rela_va = EX_BASE + rela_off;
    uint64_t file_size = (uint64_t)data_off_file + rw_file_size;

    s_ex_code_va = code_va;
    for (uint32_t i = 0; i < nimports; i++) {
        s_ex_imports[i].thunk_off = thunks_rel + i * 6u;
        s_ex_imports[i].got_off = i * 8u;
    }

    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "cannot allocate ELF image");
    memcpy(file + interp_off, interp, interp_size);
    if (const_size) memcpy(file + const_off, g_cf.str_pool, const_size);
    if (data_size) memcpy(file + data_off_file + data_rel, g_cf.data_arena, data_size);
    memcpy(file + dynstr_off, dynstr, dynstr_len);

    cf_fabric_write_enable();
    cf_x64_patch_image(code_va, globals_va, const_va, false, ex_import_va);
    memcpy(file + text_off, g_cf.jit_buf, g_cf.jit_len);
    cf_fabric_exec_enable();

    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t *t = file + text_off + s_ex_imports[i].thunk_off;
        uint64_t slot_va = got_va + i * 8u;
        uint64_t thunk_va = thunks_va + i * 6u;
        t[0] = 0xFF; t[1] = 0x25;
        ex_put32(t + 2, (uint32_t)(int64_t)(slot_va - (thunk_va + 6u)));
    }

    /* Entry stub: optionally run the initializer core, then call
     * __libc_start_main(main, argc, argv, 0, 0, 0, stack_end). */
    uint8_t *entry = file + text_off + entry_rel;
    uint32_t w = 0;
    if (has_init) {
        uint64_t init_va = code_va + g_cf.cores[g_cf.init_core_id].jit_offset;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(init_va - (entry_va + w + 4u)));
        w += 4;
    }
    entry[w++] = 0x48; entry[w++] = 0x8B; entry[w++] = 0x34; entry[w++] = 0x24; /* mov rsi,[rsp] */
    entry[w++] = 0x48; entry[w++] = 0x8D; entry[w++] = 0x54; entry[w++] = 0x24; entry[w++] = 0x08; /* lea rdx,[rsp+8] */
    entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0xE0; /* mov rax,rsp */
    entry[w++] = 0x48; entry[w++] = 0x83; entry[w++] = 0xE4; entry[w++] = 0xF0; /* and rsp,-16 */
    entry[w++] = 0x48; entry[w++] = 0x83; entry[w++] = 0xEC; entry[w++] = 0x10; /* sub rsp,16 */
    entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0x04; entry[w++] = 0x24; /* mov [rsp],rax */
    entry[w++] = 0x48; entry[w++] = 0xBF; /* movabs rdi,imm64 */
    uint64_t main_va = code_va + g_cf.cores[g_cf.main_core_id].jit_offset;
    ex_put64(entry + w, main_va); w += 8;
    entry[w++] = 0x31; entry[w++] = 0xC9; /* xor ecx,ecx */
    entry[w++] = 0x45; entry[w++] = 0x31; entry[w++] = 0xC0; /* xor r8d,r8d */
    entry[w++] = 0x45; entry[w++] = 0x31; entry[w++] = 0xC9; /* xor r9d,r9d */
    int start_idx = ex_find_import("__libc_start_main");
    uint64_t start_va = thunks_va + (uint32_t)start_idx * 6u;
    entry[w++] = 0xE8;
    ex_put32(entry + w, (uint32_t)(int64_t)(start_va - (entry_va + w + 4u)));
    w += 4;
    entry[w++] = 0x0F; entry[w++] = 0x0B; /* ud2 */

    /* Dynsym. */
    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t *se = file + dynsym_off + (i + 1u) * 24u;
        ex_put32(se + 0, name_off[i]);
        se[4] = 0x10; /* STB_GLOBAL | STT_NOTYPE */
        ex_put16(se + 6, 0);
    }
    /* SysV hash. */
    uint32_t *buckets = calloc(nbucket, 4), *chains = calloc(nsyms, 4);
    if (!buckets || !chains) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nimports; i++) {
        uint32_t h = 0;
        for (const char *q = s_ex_imports[i].name; *q; q++) {
            h = (h << 4) + (uint8_t)*q;
            uint32_t g = h & 0xf0000000u;
            if (g) h ^= g >> 24;
            h &= ~g;
        }
        uint32_t b = h % nbucket;
        chains[i + 1] = buckets[b];
        buckets[b] = i + 1;
    }
    ex_put32(file + hash_off, nbucket);
    ex_put32(file + hash_off + 4, nsyms);
    for (uint32_t i = 0; i < nbucket; i++) ex_put32(file + hash_off + 8 + i * 4, buckets[i]);
    for (uint32_t i = 0; i < nsyms; i++)
        ex_put32(file + hash_off + 8 + nbucket * 4 + i * 4, chains[i]);
    free(buckets); free(chains);
    /* R_X86_64_GLOB_DAT = 6; rela entries for every GOT slot. */
    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t *re = file + rela_off + i * 24u;
        ex_put64(re + 0, got_va + i * 8u);
        ex_put64(re + 8, ((uint64_t)(i + 1) << 32) | 6u);
        ex_put64(re + 16, 0);
    }
    /* Dynamic table. */
    uint8_t *dyn = file + data_off_file + dynamic_rel;
    uint64_t dynvals[10][2] = {
        {1, needed_off}, {4, hash_va}, {5, dynstr_va}, {6, dynsym_va},
        {10, dynstr_len}, {11, 24}, {7, rela_va}, {8, rela_size},
        {9, 24}, {0, 0},
    };
    for (unsigned i = 0; i < 10; i++) {
        ex_put64(dyn + i * 16, dynvals[i][0]);
        ex_put64(dyn + i * 16 + 8, dynvals[i][1]);
    }
    /* Program headers and ELF header. */
    ex_phdr(file + 64 + 0 * 56, 3, 4, interp_off, EX_BASE + interp_off,
            interp_size, interp_size, 1);
    ex_phdr(file + 64 + 1 * 56, 1, 5, 0, EX_BASE, rx_end,
            ex_align(rx_end, EX_PAGE), EX_PAGE);
    ex_phdr(file + 64 + 2 * 56, 1, 6, data_off_file, rw_va, rw_file_size,
            rw_memsz, EX_PAGE);
    ex_phdr(file + 64 + 3 * 56, 2, 6, data_off_file + dynamic_rel, dynamic_va,
            dynamic_size, dynamic_size, 8);
    ex_phdr(file + 64 + 4 * 56, 0x6474e551u, 6, 0, 0, 0, 0, 16);
    static const uint8_t ident[16] = { 0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    memcpy(file, ident, 16);
    ex_put16(file + 16, 2);  /* ET_EXEC */
    ex_put16(file + 18, 62); /* EM_X86_64 */
    ex_put32(file + 20, 1);
    ex_put64(file + 24, entry_va);
    ex_put64(file + 32, 64);
    ex_put64(file + 40, 0);
    ex_put32(file + 48, 0);
    ex_put16(file + 52, 64);
    ex_put16(file + 54, 56);
    ex_put16(file + 56, 5);
    ex_put16(file + 58, 0);
    ex_put16(file + 60, 0);
    ex_put16(file + 62, 0);

    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size &&
              fclose(out) == 0;
    free(file); free(dynstr); free(name_off);
    if (!ok) {
        fprintf(stderr, "cfabric: cannot write '%s'\n", path);
        return 1;
    }
    return 0;
}