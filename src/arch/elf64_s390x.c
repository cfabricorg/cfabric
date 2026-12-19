/* ============================================================================
 * CFabric - s390x (IBM z/Architecture) ELF64 writers
 *
 * Two output forms share the backend:
 *   - a Linux ET_EXEC image with a syscall-only _start (no interpreter), and
 *     a relocatable ET_REL object for linking with a real s390x toolchain;
 *   - a z/OS UNIX System Services ELF64 image or object using non-XPLINK OS
 *     linkage at the process entry point.
 *
 * The emitter materialises every symbol address through an eight-byte literal
 * pool slot, so the writer only has to patch those slots (image mode) or turn
 * them into R_390_64 relocations (object mode).  BRASL calls are
 * R_390_PLT32DBL relocations.
 *
 * z/OS string literals are translated to EBCDIC (CP037); identifiers in the
 * symbol tables stay ASCII, as z/OS ELF expects.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define S390X_EM_MACHINE 22u
#define S390X_EI_CLASS64  2u
#define S390X_EI_DATA2MSB 2u

#define S390X_TEXT_VADDR  0x01000000ull
#define S390X_DATA_VADDR  0x02000000ull
#define S390X_STUB_SLOT   256u

/* ELF64 relocation types. */
#define R_390_64        22u
#define R_390_PLT32DBL  20u

static void put16(uint8_t *p, uint32_t *o, uint32_t v) {
    p[(*o)++] = (uint8_t)(v >> 8);
    p[(*o)++] = (uint8_t)v;
}
static void put32(uint8_t *p, uint32_t *o, uint32_t v) {
    p[(*o)++] = (uint8_t)(v >> 24);
    p[(*o)++] = (uint8_t)(v >> 16);
    p[(*o)++] = (uint8_t)(v >> 8);
    p[(*o)++] = (uint8_t)v;
}
static void put64(uint8_t *p, uint32_t *o, uint64_t v) {
    put32(p, o, (uint32_t)(v >> 32));
    put32(p, o, (uint32_t)v);
}
static size_t align_up(size_t v, size_t a) { return (v + a - 1u) & ~(a - 1u); }

/* ------------------------------------------------------------------------- */
/* Image writer (PT_LOAD segments)                                           */
/* ------------------------------------------------------------------------- */
static uint32_t s390x_patch_image(uint8_t *code, uint32_t code_len,
                                  uint32_t entry_off, uint32_t init_off, bool has_init,
                                  uint64_t code_vaddr, uint64_t data_vaddr) {
    for (uint32_t i = 0, n = cf_s390x_fixup_count(); i < n; i++) {
        uint32_t off, kind, target;
        cf_s390x_fixup_get(i, &off, &kind, &target);
        if (off + 8u > code_len) continue;
        uint64_t val = 0;
        bool patch = true;
        switch (kind) {
        case CF_S390X_FIX_POOL_STR:
            /* Strings follow the code inside the text segment. */
            val = code_vaddr + code_len + target;
            break;
        case CF_S390X_FIX_POOL_GLOB:
            val = data_vaddr + target;
            break;
        case CF_S390X_FIX_POOL_CORE:
            if (target >= g_cf.core_count) cf_die(0, "s390x: bad core address fixup");
            val = code_vaddr + g_cf.cores[target].jit_offset;
            break;
        case CF_S390X_FIX_POOL_LABEL: {
            uint32_t lbl = cf_s390x_label_offset(target);
            if (lbl == 0xFFFFFFFFu) cf_die(0, "s390x: bad label address fixup");
            val = code_vaddr + lbl;
            break;
        }
        case CF_S390X_FIX_POOL_TEXT:
            val = code_vaddr + target;
            break;
        case CF_S390X_FIX_POOL_ZERO:
            val = 0;
            break;
        default:
            patch = false;
            break;
        }
        if (!patch) continue;
        code[off + 0] = (uint8_t)(val >> 56);
        code[off + 1] = (uint8_t)(val >> 48);
        code[off + 2] = (uint8_t)(val >> 40);
        code[off + 3] = (uint8_t)(val >> 32);
        code[off + 4] = (uint8_t)(val >> 24);
        code[off + 5] = (uint8_t)(val >> 16);
        code[off + 6] = (uint8_t)(val >> 8);
        code[off + 7] = (uint8_t)val;
    }

    /* Entry stub calls: BRASL displacements relative to the stub address. */
    (void)entry_off;
    (void)init_off;
    (void)has_init;
    return 0;
}

/* Build the 256-byte entry stub.  Returns the stub length. */
static uint32_t s390x_linux_stub(uint8_t *stub, uint32_t cap,
                                 uint32_t main_off, uint32_t init_off, bool has_init) {
    uint32_t p = 0;
    memset(stub, 0, cap);

    if (has_init) {
        /* Call the initializer with no arguments. */
        uint32_t call = p;
        p += 6;
        int32_t disp = (int32_t)((int64_t)S390X_STUB_SLOT + (int64_t)init_off -
                                 (int64_t)call) / 2;
        stub[call + 0] = 0xC0;
        stub[call + 1] = 0xE5;      /* brasl %r14 */
        stub[call + 2] = (uint8_t)((uint32_t)disp >> 24);
        stub[call + 3] = (uint8_t)((uint32_t)disp >> 16);
        stub[call + 4] = (uint8_t)((uint32_t)disp >> 8);
        stub[call + 5] = (uint8_t)disp;
    }

    /* argc = *(long *)sp; argv = sp + 8; envp = argv + 8*(argc+1). */
    stub[p++] = 0xE3; stub[p++] = 0x20; stub[p++] = 0xF0; stub[p++] = 0x00;
    stub[p++] = 0x00; stub[p++] = 0x04;                 /* lg %r2,0(%r15) */
    stub[p++] = 0xE3; stub[p++] = 0x30; stub[p++] = 0xF0; stub[p++] = 0x08;
    stub[p++] = 0x00; stub[p++] = 0x71;                 /* lay %r3,8(%r15) */
    stub[p++] = 0xEB; stub[p++] = 0x42; stub[p++] = 0x00;
    stub[p++] = 0x03; stub[p++] = 0x00; stub[p++] = 0x0D; /* sllg %r4,%r2,3 */
    stub[p++] = 0xE3; stub[p++] = 0x44; stub[p++] = 0x30; stub[p++] = 0x08;
    stub[p++] = 0x00; stub[p++] = 0x71;                 /* lay %r4,8(%r4,%r3) */

    uint32_t call = p;
    p += 6;
    int32_t disp = (int32_t)((int64_t)S390X_STUB_SLOT + (int64_t)main_off -
                             (int64_t)call) / 2;
    stub[call + 0] = 0xC0;
    stub[call + 1] = 0xE5;          /* brasl %r14, main */
    stub[call + 2] = (uint8_t)((uint32_t)disp >> 24);
    stub[call + 3] = (uint8_t)((uint32_t)disp >> 16);
    stub[call + 4] = (uint8_t)((uint32_t)disp >> 8);
    stub[call + 5] = (uint8_t)disp;

    stub[p++] = 0xA7; stub[p++] = 0x19; stub[p++] = 0x00; stub[p++] = 0xF8;
    /* lghi %r1,248 (exit_group) */
    stub[p++] = 0x0A; stub[p++] = 0x00;                 /* svc 0 */
    if (p > cap) cf_die(0, "s390x: entry stub overflows its slot");
    return p;
}

void cf_bm_s390x_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    if (g_cf.target_os == CF_OS_ZOS)
        cf_die(0, "s390x/zOS: -o is not available; build an object with -c and "
                  "link it with the z/OS C runtime (the standalone image writer "
                  "has no z/OS startup or stack)");
    uint32_t text_file = 0x1000u;
    uint32_t text_vaddr = (uint32_t)S390X_TEXT_VADDR;
    uint64_t code_vaddr = (uint64_t)text_vaddr + S390X_STUB_SLOT;
    uint64_t data_vaddr = S390X_DATA_VADDR;
    uint32_t str_base = S390X_STUB_SLOT + code_len;
    uint32_t text_size = str_base + str_len;
    uint32_t data_size = (data_used + 7u) & ~7u;
    if (data_size == 0u) data_size = 8u;

    uint8_t *code_copy = malloc(code_len ? code_len : 1u);
    uint8_t *str_copy = malloc(str_len ? str_len : 1u);
    if (!code_copy || !str_copy) cf_die(0, "s390x: out of memory");
    if (code_len) memcpy(code_copy, code, code_len);
    if (str_len) memcpy(str_copy, str_pool, str_len);

    s390x_patch_image(code_copy, code_len, entry_off, init_off, has_init,
                      code_vaddr, data_vaddr);

    uint8_t stub[S390X_STUB_SLOT];
    uint32_t stub_len = s390x_linux_stub(stub, sizeof stub, entry_off, init_off, has_init);

    uint32_t data_file = (uint32_t)align_up((size_t)text_file + text_size, 8u);
    uint32_t image_size = data_file + data_size;

    uint8_t *image = calloc(1, image_size ? image_size : 1u);
    if (!image) cf_die(0, "s390x: out of memory");

    uint32_t p = 0;
    /* ELF64 header. */
    image[p++] = 0x7F; image[p++] = 'E'; image[p++] = 'L'; image[p++] = 'F';
    image[p++] = S390X_EI_CLASS64;
    image[p++] = S390X_EI_DATA2MSB;
    image[p++] = 1;             /* EV_CURRENT */
    image[p++] = 0;             /* ELFOSABI_NONE */
    for (unsigned i = 0; i < 8; i++) image[p++] = 0;
    put16(image, &p, 2);        /* ET_EXEC */
    put16(image, &p, S390X_EM_MACHINE);
    put32(image, &p, 1);        /* e_version */
    put64(image, &p, (uint64_t)text_vaddr);  /* e_entry: the stub */
    put64(image, &p, 64);       /* e_phoff */
    put64(image, &p, 0);        /* e_shoff */
    put32(image, &p, 0);        /* e_flags */
    put16(image, &p, 64);       /* e_ehsize */
    put16(image, &p, 56);       /* e_phentsize */
    put16(image, &p, 3);        /* e_phnum */
    put16(image, &p, 64);       /* e_shentsize */
    put16(image, &p, 0);        /* e_shnum */
    put16(image, &p, 0);        /* e_shstrndx */

    /* PT_LOAD text (R|X). */
    put32(image, &p, 1);
    put32(image, &p, 5);        /* PF_R|PF_X */
    put64(image, &p, text_file);
    put64(image, &p, (uint64_t)text_vaddr);
    put64(image, &p, (uint64_t)text_vaddr);
    put64(image, &p, text_size);
    put64(image, &p, text_size);
    put64(image, &p, 0x1000);

    /* PT_LOAD data (R|W). */
    put32(image, &p, 1);
    put32(image, &p, 6);        /* PF_R|PF_W */
    put64(image, &p, data_file);
    put64(image, &p, data_vaddr);
    put64(image, &p, data_vaddr);
    put64(image, &p, data_size);
    put64(image, &p, data_size);
    put64(image, &p, 0x1000);

    /* PT_GNU_STACK (non-executable stack). */
    put32(image, &p, 0x6474E551u);
    put32(image, &p, 6);
    put64(image, &p, 0);
    put64(image, &p, 0);
    put64(image, &p, 0);
    put64(image, &p, 0);
    put64(image, &p, 0);
    put64(image, &p, 0x10);

    /* Text: stub slot, code, strings. */
    memcpy(image + text_file, stub, stub_len);
    if (code_len) memcpy(image + text_file + S390X_STUB_SLOT, code_copy, code_len);
    if (str_len) memcpy(image + text_file + str_base, str_copy, str_len);

    /* Data arena: the file already contains the zero fill. */
    if (data_size && g_cf.data_used)
        memcpy(image + data_file, g_cf.data_arena, g_cf.data_used);

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);
    if (fwrite(image, 1, image_size, fp) != image_size) {
        fclose(fp);
        cf_die(0, "short write to '%s'", out_path);
    }
    fclose(fp);
    free(image);
    free(code_copy);
    free(str_copy);
}

/* ------------------------------------------------------------------------- */
/* Relocatable object writer                                                 */
/* ------------------------------------------------------------------------- */
typedef struct {
    char     name[CF_IDENT_SIZE];
    uint64_t value;
    uint32_t size;
    uint16_t shndx;
    uint8_t  info;
} S390xSym;

typedef struct {
    uint64_t off;
    uint32_t sym;
    uint32_t type;
    int64_t  addend;
} S390xRela;

static void data_store(uint8_t *d, uint32_t cap, uint32_t off, uint64_t val, unsigned width) {
    if (off + width > cap) cf_die(0, "s390x: initializer outside .data");
    for (unsigned b = 0; b < width; b++)
        d[off + b] = (uint8_t)(val >> ((width - 1u - b) * 8));   /* big-endian */
}

#define S390X_SEC_NULL    0u
#define S390X_SEC_TEXT    1u
#define S390X_SEC_RODATA  2u
#define S390X_SEC_DATA    3u
#define S390X_SEC_RELA    4u
#define S390X_SEC_SYMTAB  5u
#define S390X_SEC_STRTAB  6u
#define S390X_SEC_SHSTR   7u
#define S390X_SEC_RELADATA 8u
#define S390X_SEC_BSS     9u
#define S390X_SEC_COUNT   10u
#define S390X_ZOS_STACK   (1u << 20)   /* static z/OS wrapper stack */

#define STB_LOCAL  0u
#define STB_GLOBAL 1u
#define STT_OBJECT 1u
#define STT_FUNC   2u
#define STT_SECTION 3u

static uint32_t str_append(char *buf, uint32_t *len, uint32_t cap, const char *s) {
    uint32_t at = *len;
    uint32_t n = (uint32_t)strlen(s) + 1u;
    if (*len + n > cap) cf_die(0, "s390x: string table overflow");
    memcpy(buf + *len, s, n);
    *len += n;
    return at;
}

int cf_s390x_write_elf_object(const char *path) {
    bool zos = g_cf.target_os == CF_OS_ZOS;
    uint32_t code_len = g_cf.jit_len;
    uint32_t str_len = g_cf.str_used;
    uint32_t data_len = g_cf.data_used;

    uint32_t code_cap = code_len + 64u;
    uint8_t *code = malloc(code_cap ? code_cap : 1u);
    uint8_t *strings = malloc(str_len ? str_len : 1u);
    uint8_t *data_bytes = calloc(data_len ? data_len : 1u, 1);
    if (!code || !strings || !data_bytes) cf_die(0, "s390x: out of memory");
    if (code_len) memcpy(code, g_cf.jit_buf, code_len);
    if (str_len) memcpy(strings, g_cf.str_pool, str_len);
    if (data_len) memcpy(data_bytes, g_cf.data_arena, data_len);

    /* z/OS: the C runtime calls main with non-XPLINK OS linkage (parameter
     * list in r1, result in r15, and no stack pointer in r15).  The emitter
     * uses r15 as a downward stack pointer, so the wrapper establishes one
     * from a static stack in .bss, then calls the internal body.  Linux
     * objects need no wrapper: the System V main(argc, argv, envp) convention
     * already matches r2/r3/r4. */
    uint32_t main_wrapper_off = 0, main_wrapper_len = 0;
    uint32_t main_wrapper_pool = 0;
    uint32_t bss_size = zos ? S390X_ZOS_STACK : 0u;
    if (zos && g_cf.main_core_id >= 0 &&
        cf_core_has_body(&g_cf.cores[g_cf.main_core_id])) {
        uint8_t *w = code + code_len;
        uint32_t p = 0;
        uint32_t larl = p;
        p += 6;                                                     /* larl r15,pool */
        w[p++] = 0xE3; w[p++] = 0xF0; w[p++] = 0xF0; w[p++] = 0x00;
        w[p++] = 0x00; w[p++] = 0x04;                               /* lg r15,0(r15) */
        w[p++] = 0xE3; w[p++] = 0xE0; w[p++] = 0xF0; w[p++] = 0x00;
        w[p++] = 0x00; w[p++] = 0x24;                               /* stg r14,0(r15) */
        w[p++] = 0xE3; w[p++] = 0x20; w[p++] = 0x10; w[p++] = 0x00;
        w[p++] = 0x00; w[p++] = 0x04;                               /* lg r2,0(r1) */
        w[p++] = 0xE3; w[p++] = 0x20; w[p++] = 0x20; w[p++] = 0x00;
        w[p++] = 0x00; w[p++] = 0x14;                               /* lgf r2,0(r2) */
        w[p++] = 0xE3; w[p++] = 0x30; w[p++] = 0x10; w[p++] = 0x08;
        w[p++] = 0x00; w[p++] = 0x04;                               /* lg r3,8(r1) */
        w[p++] = 0xE3; w[p++] = 0x30; w[p++] = 0x30; w[p++] = 0x00;
        w[p++] = 0x00; w[p++] = 0x04;                               /* lg r3,0(r3) */
        w[p++] = 0xE3; w[p++] = 0x40; w[p++] = 0x10; w[p++] = 0x10;
        w[p++] = 0x00; w[p++] = 0x04;                               /* lg r4,16(r1) */
        w[p++] = 0xE3; w[p++] = 0x40; w[p++] = 0x40; w[p++] = 0x00;
        w[p++] = 0x00; w[p++] = 0x04;                               /* lg r4,0(r4) */
        uint32_t call = p;
        p += 6;
        int32_t disp = (int32_t)((int64_t)g_cf.cores[g_cf.main_core_id].jit_offset -
                                 (int64_t)(code_len + call)) / 2;
        w[call + 0] = 0xC0;
        w[call + 1] = 0xE5;
        w[call + 2] = (uint8_t)((uint32_t)disp >> 24);
        w[call + 3] = (uint8_t)((uint32_t)disp >> 16);
        w[call + 4] = (uint8_t)((uint32_t)disp >> 8);
        w[call + 5] = (uint8_t)disp;
        w[p++] = 0xE3; w[p++] = 0xE0; w[p++] = 0xF0; w[p++] = 0x00;
        w[p++] = 0x00; w[p++] = 0x04;                               /* lg r14,0(r15) */
        w[p++] = 0xB9; w[p++] = 0x04; w[p++] = 0x00; w[p++] = 0xF2; /* lgr r15,r2 */
        w[p++] = 0x07; w[p++] = 0xFE;                               /* br r14 */
        main_wrapper_pool = code_len + p;
        memset(w + p, 0, 8);                                        /* .bss address */
        p += 8;
        /* larl r15, <pool> */
        int32_t ldisp = (int32_t)((int64_t)(code_len + main_wrapper_pool) -
                                  (int64_t)(code_len + larl)) / 2;
        w[larl + 0] = 0xC0;
        w[larl + 1] = 0xF0;
        w[larl + 2] = (uint8_t)((uint32_t)ldisp >> 24);
        w[larl + 3] = (uint8_t)((uint32_t)ldisp >> 16);
        w[larl + 4] = (uint8_t)((uint32_t)ldisp >> 8);
        w[larl + 5] = (uint8_t)ldisp;
        main_wrapper_off = code_len;
        main_wrapper_len = p;
        code_len += p;
    }

    /* Collect symbols: three section symbols, then local cores, then global
     * cores, then undefined externals. */
    static S390xSym syms[8192];
    uint32_t nsyms = 0;
    uint32_t core_sym[4096];
    uint32_t extern_sym[4096];
    for (uint32_t i = 0; i < 4096u; i++) { core_sym[i] = 0; extern_sym[i] = 0; }

    memset(syms, 0, sizeof syms);
    nsyms = 1;  /* index 0 is the null symbol */
    syms[nsyms].shndx = S390X_SEC_TEXT;
    syms[nsyms].info = (uint8_t)(STB_LOCAL << 4 | STT_SECTION);
    nsyms++;
    syms[nsyms].shndx = S390X_SEC_RODATA;
    syms[nsyms].info = (uint8_t)(STB_LOCAL << 4 | STT_SECTION);
    nsyms++;
    syms[nsyms].shndx = S390X_SEC_DATA;
    syms[nsyms].info = (uint8_t)(STB_LOCAL << 4 | STT_SECTION);
    nsyms++;
    syms[nsyms].shndx = S390X_SEC_BSS;
    syms[nsyms].info = (uint8_t)(STB_LOCAL << 4 | STT_SECTION);
    nsyms++;
    uint32_t first_global = nsyms;

    /* Local symbols must precede the global ones (sh_info). */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!cf_core_has_body(core) || core->name[0] == '\0' || !core->is_static) continue;
        if (nsyms >= 8192u) cf_die(0, "s390x: too many symbols");
        snprintf(syms[nsyms].name, sizeof syms[nsyms].name, "%s", core->name);
        syms[nsyms].value = core->jit_offset;
        syms[nsyms].shndx = S390X_SEC_TEXT;
        syms[nsyms].info = (uint8_t)(STB_LOCAL << 4 | STT_FUNC);
        core_sym[c] = nsyms++;
    }
    first_global = nsyms;

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!cf_core_has_body(core) || core->name[0] == '\0' || core->is_static) continue;
        if (nsyms >= 8192u) cf_die(0, "s390x: too many symbols");
        snprintf(syms[nsyms].name, sizeof syms[nsyms].name, "%s", core->name);
        if (zos && (int32_t)c == g_cf.main_core_id && main_wrapper_len) {
            syms[nsyms].value = main_wrapper_off;
            syms[nsyms].size = main_wrapper_len;
        } else {
            syms[nsyms].value = core->jit_offset;
        }
        syms[nsyms].shndx = S390X_SEC_TEXT;
        syms[nsyms].info = (uint8_t)(STB_GLOBAL << 4 | STT_FUNC);
        core_sym[c] = nsyms++;
    }

    for (uint32_t e = 0; e < g_cf.extern_count; e++) {
        ExternFn *ef = &g_cf.externs[e];
        if (!ef->name[0] || nsyms >= 8192u) continue;
        snprintf(syms[nsyms].name, sizeof syms[nsyms].name, "%s", ef->name);
        syms[nsyms].shndx = 0;   /* SHN_UNDEF */
        syms[nsyms].info = (uint8_t)(STB_GLOBAL << 4 | (ef->is_var ? STT_OBJECT : STT_FUNC));
        extern_sym[e] = nsyms++;
    }

    /* Named data objects, so other translation units can resolve them. */
    static uint32_t global_sym[4096];
    for (uint32_t g = 0; g < 4096u; g++) global_sym[g] = 0;
    for (uint32_t g = 0; g < g_cf.global_count; g++) {
        GlobalVar *var = &g_cf.globals[g];
        if (var->replacement || !var->name[0] || nsyms >= 8192u) continue;
        snprintf(syms[nsyms].name, sizeof syms[nsyms].name, "%s", var->name);
        syms[nsyms].value = var->data_off;
        syms[nsyms].size = var->byte_size;
        syms[nsyms].shndx = S390X_SEC_DATA;
        syms[nsyms].info = (uint8_t)(STB_GLOBAL << 4 | STT_OBJECT);
        global_sym[g] = nsyms++;
    }

    /* Apply the frontend's global initializers to .data.  Scalar values are
     * byte-swapped for the big-endian file; pointers become R_390_64
     * relocations in .rela.data. */
    static S390xRela drelas[4096];
    uint32_t ndrelas = 0;
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *init = &g_cf.global_inits[i];
        uint32_t width = cf_mem_width(init->mem_kind);
        if (init->data_off + width > data_len) continue;
        if (init->sym_kind == INIT_VALUE) {
            data_store(data_bytes, data_len, init->data_off, (uint64_t)init->val, width);
            continue;
        }
        if (init->sym_kind == INIT_MASKED_BYTE) {
            data_bytes[init->data_off] =
                (uint8_t)((data_bytes[init->data_off] & ~init->sym_id) | init->val);
            continue;
        }
        uint32_t sym = 0;
        int64_t addend = init->val;
        switch (init->sym_kind) {
        case INIT_STRING: sym = 2u; break;                 /* .rodata */
        case INIT_GLOBAL:
            sym = 3u;                                      /* .data */
            addend += (int64_t)g_cf.globals[init->sym_id].data_off;
            break;
        case INIT_CORE:
            sym = (init->sym_id < g_cf.core_count) ? core_sym[init->sym_id] : 0u;
            break;
        case INIT_EXTERN:
            sym = (init->sym_id < g_cf.extern_count) ? extern_sym[init->sym_id] : 0u;
            break;
        case INIT_LABEL:
            sym = 1u;                                      /* .text */
            addend = (int64_t)cf_s390x_label_offset((uint32_t)init->sym_id);
            break;
        default:
            continue;
        }
        if (sym == 0 || ndrelas >= 4096u) continue;
        data_store(data_bytes, data_len, init->data_off, (uint64_t)addend, 8);
        drelas[ndrelas].off = init->data_off;
        drelas[ndrelas].sym = sym;
        drelas[ndrelas].type = R_390_64;
        drelas[ndrelas].addend = addend;
        ndrelas++;
    }

    /* Build relocations from the emitter's fixups. */
    static S390xRela relas[16384];
    uint32_t nrelas = 0;
    for (uint32_t i = 0, n = cf_s390x_fixup_count(); i < n; i++) {
        uint32_t off, kind, target;
        cf_s390x_fixup_get(i, &off, &kind, &target);
        uint32_t sym = 0;
        uint32_t type = R_390_64;
        int64_t addend = 0;
        switch (kind) {
        case CF_S390X_FIX_EXTERN_CALL:
            if (target >= g_cf.extern_count) continue;
            sym = extern_sym[target];
            type = R_390_PLT32DBL;
            addend = 2;
            break;
        case CF_S390X_FIX_CORE_CALL:
            if (target >= g_cf.core_count) continue;
            sym = core_sym[target];
            type = R_390_PLT32DBL;
            addend = 2;
            break;
        case CF_S390X_FIX_POOL_STR:
            sym = 2u;              /* .rodata section symbol */
            addend = (int64_t)target;
            break;
        case CF_S390X_FIX_POOL_GLOB:
            sym = 3u;              /* .data section symbol */
            addend = (int64_t)target;
            break;
        case CF_S390X_FIX_POOL_CORE:
            if (target >= g_cf.core_count) continue;
            sym = core_sym[target];
            break;
        case CF_S390X_FIX_POOL_LABEL:
        case CF_S390X_FIX_POOL_TEXT:
            sym = 1u;              /* .text section symbol */
            addend = (int64_t)target;
            break;
        case CF_S390X_FIX_POOL_ZERO:
            continue;
        default:
            continue;
        }
        if (sym == 0) continue;
        if (nrelas >= 16384u) cf_die(0, "s390x: too many relocations");
        relas[nrelas].off = off;
        relas[nrelas].sym = sym;
        relas[nrelas].type = type;
        relas[nrelas].addend = addend;
        nrelas++;
    }
    if (main_wrapper_len) {
        if (nrelas >= 16384u) cf_die(0, "s390x: too many relocations");
        /* The wrapper loads its static stack from this .text pool slot. */
        relas[nrelas].off = main_wrapper_pool;
        relas[nrelas].sym = 4u;              /* .bss section symbol */
        relas[nrelas].type = R_390_64;
        relas[nrelas].addend = (int64_t)S390X_ZOS_STACK - 8;
        nrelas++;
    }

    /* Lay out the file. */
    uint32_t ehdr_size = 64u;
    uint32_t text_off = ehdr_size;
    uint32_t rodata_off = (uint32_t)align_up((size_t)text_off + code_len, 8u);
    uint32_t data_off = (uint32_t)align_up((size_t)rodata_off + str_len, 8u);
    uint32_t rela_off = (uint32_t)align_up((size_t)data_off + data_len, 8u);
    uint32_t rela_data_off = (uint32_t)align_up((size_t)rela_off + (size_t)nrelas * 24u, 8u);
    uint32_t symtab_off = (uint32_t)align_up((size_t)rela_data_off + (size_t)ndrelas * 24u, 8u);
    uint32_t symtab_size = (uint32_t)(nsyms * 24u);

    static char strtab[1u << 20];
    static char shstrtab[256];
    uint32_t strtab_len = 1, shstr_len = 1;
    strtab[0] = '\0';
    shstrtab[0] = '\0';

    uint32_t sym_name[8192] = {0};
    for (uint32_t i = 1; i < nsyms; i++)
        sym_name[i] = syms[i].name[0] ? str_append(strtab, &strtab_len, sizeof strtab, syms[i].name) : 0;

    uint32_t n_text = str_append(shstrtab, &shstr_len, sizeof shstrtab, ".text");
    uint32_t n_rodata = str_append(shstrtab, &shstr_len, sizeof shstrtab, ".rodata");
    uint32_t n_data = str_append(shstrtab, &shstr_len, sizeof shstrtab, ".data");
    uint32_t n_rela = str_append(shstrtab, &shstr_len, sizeof shstrtab, ".rela.text");
    uint32_t n_reladata = str_append(shstrtab, &shstr_len, sizeof shstrtab, ".rela.data");
    uint32_t n_bss = str_append(shstrtab, &shstr_len, sizeof shstrtab, ".bss");
    uint32_t n_sym = str_append(shstrtab, &shstr_len, sizeof shstrtab, ".symtab");
    uint32_t n_str = str_append(shstrtab, &shstr_len, sizeof shstrtab, ".strtab");
    uint32_t n_shstr = str_append(shstrtab, &shstr_len, sizeof shstrtab, ".shstrtab");

    uint32_t strtab_off = (uint32_t)align_up((size_t)symtab_off + symtab_size, 1u);
    uint32_t shstr_off = strtab_off + strtab_len;
    uint32_t shoff = (uint32_t)align_up((size_t)shstr_off + shstr_len, 8u);
    uint32_t total = shoff + S390X_SEC_COUNT * 64u;

    uint8_t *out = calloc(1, total ? total : 1u);
    if (!out) cf_die(0, "s390x: out of memory");

    uint32_t p = 0;
    out[p++] = 0x7F; out[p++] = 'E'; out[p++] = 'L'; out[p++] = 'F';
    out[p++] = S390X_EI_CLASS64;
    out[p++] = S390X_EI_DATA2MSB;
    out[p++] = 1;
    out[p++] = 0;
    for (unsigned i = 0; i < 8; i++) out[p++] = 0;
    put16(out, &p, 1);          /* ET_REL */
    put16(out, &p, S390X_EM_MACHINE);
    put32(out, &p, 1);
    put64(out, &p, 0);          /* e_entry */
    put64(out, &p, 0);          /* e_phoff */
    put64(out, &p, shoff);      /* e_shoff */
    put32(out, &p, 0);          /* e_flags */
    put16(out, &p, 64);
    put16(out, &p, 0);
    put16(out, &p, 0);
    put16(out, &p, 64);
    put16(out, &p, S390X_SEC_COUNT);
    put16(out, &p, S390X_SEC_SHSTR);

    if (code_len) memcpy(out + text_off, code, code_len);
    if (str_len) memcpy(out + rodata_off, strings, str_len);
    if (data_len) memcpy(out + data_off, data_bytes, data_len);

    p = rela_off;
    for (uint32_t i = 0; i < nrelas; i++) {
        put64(out, &p, relas[i].off);
        put64(out, &p, ((uint64_t)relas[i].sym << 32) | relas[i].type);
        put64(out, &p, (uint64_t)relas[i].addend);
    }
    p = rela_data_off;
    for (uint32_t i = 0; i < ndrelas; i++) {
        put64(out, &p, drelas[i].off);
        put64(out, &p, ((uint64_t)drelas[i].sym << 32) | drelas[i].type);
        put64(out, &p, (uint64_t)drelas[i].addend);
    }

    p = symtab_off;
    for (uint32_t i = 0; i < nsyms; i++) {
        put32(out, &p, sym_name[i]);
        out[p++] = syms[i].info;
        out[p++] = 0;
        put16(out, &p, syms[i].shndx);
        put64(out, &p, syms[i].value);
        put64(out, &p, syms[i].size);
    }

    if (strtab_len) memcpy(out + strtab_off, strtab, strtab_len);
    if (shstr_len) memcpy(out + shstr_off, shstrtab, shstr_len);

    /* Section headers. */
    p = shoff;
    /* 0: NULL */
    for (unsigned i = 0; i < 64; i++) out[p++] = 0;

    /* 1: .text */
    put32(out, &p, n_text);
    put32(out, &p, 1);          /* SHT_PROGBITS */
    put64(out, &p, 6);          /* SHF_ALLOC|SHF_EXECINSTR */
    put64(out, &p, 0);
    put64(out, &p, text_off);
    put64(out, &p, code_len);
    put32(out, &p, 0);
    put32(out, &p, 0);
    put64(out, &p, 8);
    put64(out, &p, 0);

    /* 2: .rodata */
    put32(out, &p, n_rodata);
    put32(out, &p, 1);
    put64(out, &p, 2);          /* SHF_ALLOC */
    put64(out, &p, 0);
    put64(out, &p, rodata_off);
    put64(out, &p, str_len);
    put32(out, &p, 0);
    put32(out, &p, 0);
    put64(out, &p, 1);
    put64(out, &p, 0);

    /* 3: .data */
    put32(out, &p, n_data);
    put32(out, &p, 1);
    put64(out, &p, 3);          /* SHF_ALLOC|SHF_WRITE */
    put64(out, &p, 0);
    put64(out, &p, data_off);
    put64(out, &p, data_len);
    put32(out, &p, 0);
    put32(out, &p, 0);
    put64(out, &p, 8);
    put64(out, &p, 0);

    /* 4: .rela.text */
    put32(out, &p, n_rela);
    put32(out, &p, 4);          /* SHT_RELA */
    put64(out, &p, 0);
    put64(out, &p, 0);
    put64(out, &p, rela_off);
    put64(out, &p, (uint64_t)nrelas * 24u);
    put32(out, &p, S390X_SEC_SYMTAB);
    put32(out, &p, S390X_SEC_TEXT);
    put64(out, &p, 8);
    put64(out, &p, 24);

    /* 5: .symtab */
    put32(out, &p, n_sym);
    put32(out, &p, 2);          /* SHT_SYMTAB */
    put64(out, &p, 0);
    put64(out, &p, 0);
    put64(out, &p, symtab_off);
    put64(out, &p, symtab_size);
    put32(out, &p, S390X_SEC_STRTAB);
    put32(out, &p, first_global);
    put64(out, &p, 8);
    put64(out, &p, 24);

    /* 6: .strtab */
    put32(out, &p, n_str);
    put32(out, &p, 3);          /* SHT_STRTAB */
    put64(out, &p, 0);
    put64(out, &p, 0);
    put64(out, &p, strtab_off);
    put64(out, &p, strtab_len);
    put32(out, &p, 0);
    put32(out, &p, 0);
    put64(out, &p, 1);
    put64(out, &p, 0);

    /* 7: .shstrtab */
    put32(out, &p, n_shstr);
    put32(out, &p, 3);
    put64(out, &p, 0);
    put64(out, &p, 0);
    put64(out, &p, shstr_off);
    put64(out, &p, shstr_len);
    put32(out, &p, 0);
    put32(out, &p, 0);
    put64(out, &p, 1);
    put64(out, &p, 0);

    /* 8: .rela.data */
    put32(out, &p, n_reladata);
    put32(out, &p, 4);          /* SHT_RELA */
    put64(out, &p, 0);
    put64(out, &p, 0);
    put64(out, &p, rela_data_off);
    put64(out, &p, (uint64_t)ndrelas * 24u);
    put32(out, &p, S390X_SEC_SYMTAB);
    put32(out, &p, S390X_SEC_DATA);
    put64(out, &p, 8);
    put64(out, &p, 24);

    /* 9: .bss (the z/OS wrapper's static stack) */
    put32(out, &p, n_bss);
    put32(out, &p, 8);          /* SHT_NOBITS */
    put64(out, &p, 3);          /* SHF_ALLOC|SHF_WRITE */
    put64(out, &p, 0);
    put64(out, &p, data_off + data_len);
    put64(out, &p, bss_size);
    put32(out, &p, 0);
    put32(out, &p, 0);
    put64(out, &p, 16);
    put64(out, &p, 0);

    FILE *fp = fopen(path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", path);
    if (fwrite(out, 1, total, fp) != total) {
        fclose(fp);
        cf_die(0, "short write to '%s'", path);
    }
    fclose(fp);
    free(out);
    free(code);
    free(strings);
    free(data_bytes);
    return 0;
}
