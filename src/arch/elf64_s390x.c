/* ============================================================================
 * CFabric - s390x (IBM z/Architecture) ELF64 writers
 *
 * Two output forms share the backend:
 *   - a Linux ET_EXEC image with a syscall-only _start (no interpreter), and
 *     a relocatable ET_REL object for linking with a real s390x toolchain;
 *   - an experimental z/OS ELF64 object modelling non-XPLINK OS
 *     linkage at the process entry point.
 *
 * The emitter materialises every symbol address through an eight-byte literal
 * pool slot, so the writer only has to patch those slots (image mode) or turn
 * them into R_390_64 relocations (object mode).  BRASL calls are
 * R_390_PLT32DBL relocations.
 *
 * z/OS string literals are translated to EBCDIC (IBM-1047); identifiers in the
 * symbol tables stay ASCII.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "cf_elf.h"
#include "s390x_enc.h"
#include "util.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define S390X_EM_MACHINE 22u
#define S390X_EI_CLASS64  2u
#define S390X_EI_DATA2MSB 2u

#define S390X_TEXT_VADDR  0x01000000ull
#define S390X_DATA_VADDR  0x02000000ull
#define S390X_STUB_SLOT   256u
#define S390X_PAGE_SIZE   0x1000u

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
static uint32_t label_offset(uint32_t id) {
    uint32_t off = cf_s390x_label_offset(id);
    if (id >= MAX_LABELS || off == UINT32_MAX)
        cf_die(0, "s390x: undefined label %u", id);
    return off;
}

static void s390x_patch_image(uint8_t *code, uint32_t code_len,
                              uint64_t code_vaddr, uint64_t data_vaddr) {
    for (uint32_t i = 0, n = cf_s390x_fixup_count(); i < n; i++) {
        uint32_t off, kind, target;
        cf_s390x_fixup_get(i, &off, &kind, &target);
        uint64_t val;
        switch (kind) {
        case CF_S390X_FIX_POOL_STR:
            val = code_vaddr + code_len + target;
            break;
        case CF_S390X_FIX_POOL_GLOB:
            val = data_vaddr + target;
            break;
        case CF_S390X_FIX_POOL_CORE:
            if (target >= g_cf.core_count || !cf_core_has_body(&g_cf.cores[target]))
                cf_die(0, "s390x: bad core address fixup");
            val = code_vaddr + g_cf.cores[target].jit_offset;
            break;
        case CF_S390X_FIX_POOL_EXTERN:
            cf_die(0, "s390x: external address '%s' requires an object (-c)",
                   target < g_cf.extern_count ? g_cf.externs[target].name : "?");
        case CF_S390X_FIX_POOL_LABEL:
            val = code_vaddr + label_offset(target);
            break;
        case CF_S390X_FIX_POOL_TEXT:
            val = code_vaddr + target;
            break;
        case CF_S390X_FIX_POOL_ZERO:
        case CF_S390X_FIX_RESOLVED:
            continue;
        default:
            cf_die(0, "s390x: unexpected image fixup %u", kind);
        }
        if (off > code_len || code_len - off < 8u)
            cf_die(0, "s390x: literal pool outside .text");
        put64(code, &off, val);
    }
}

uint32_t cf_s390x_linux_syscall(uint8_t *buf, const char *name) {
    uint32_t p = 0;
    bool put = !strcmp(name, "putchar");
    bool single = put || !strcmp(name, "getchar");
    unsigned nr;
    if (single) {
        /* Use one byte of our caller-provided save area. */
        if (put) p += cf_s390x_enc_rxy(buf + p, 0x72, 2, 0, 15, 0);
        p += cf_s390x_enc_ri(buf + p, 0x09, 2, put ? 1 : 0);
        p += cf_s390x_enc_rre(buf + p, 0x04, 3, 15);
        p += cf_s390x_enc_ri(buf + p, 0x09, 4, 1);
        nr = put ? 4 : 3;
    } else if (!strcmp(name, "write")) nr = 4;
    else if (!strcmp(name, "read")) nr = 3;
    else if (!strcmp(name, "exit") || !strcmp(name, "_exit")) nr = CF_S390X_SYS_EXIT_GROUP;
    else if (!strcmp(name, "abort")) {
        p += cf_s390x_enc_ri(buf + p, 0x09, 2, 134);
        nr = CF_S390X_SYS_EXIT_GROUP;
    } else return 0;
    p += cf_s390x_enc_ri(buf + p, 0x09, 1, nr);
    p += cf_s390x_enc_rr(buf + p, 0x0A, 0, 0);
    if (single) {
        /* Return the unsigned byte on success and EOF on a short transfer. */
        p += cf_s390x_enc_ri(buf + p, 0x0B, 2, -1);
        p += cf_s390x_enc_ri(buf + p, 0x09, 2, -1);
        p += cf_s390x_enc_c0(buf + p, 0x04, 7, 6); /* nonzero: skip LLGC */
        p += cf_s390x_enc_rxy(buf + p, 0x90, 2, 0, 15, 0);
    }
    return p;
}

/* Reserve the callee save area before either call. The kernel's initial
 * stack (argc, argv[], NULL, envp[]) then starts at SAVE_AREA(%r15). */
uint32_t cf_s390x_linux_stub(uint8_t *stub, uint32_t main_off, uint32_t init_off,
                              bool has_init, uint32_t *call_off) {
    uint32_t p = 0;
    p += cf_s390x_enc_ri(stub + p, 0x0B, 15, -(int32_t)CF_S390X_SAVE_AREA);
    if (has_init)
        p += cf_s390x_enc_c0(stub + p, 0x05, 14, ((int32_t)init_off - (int32_t)p) / 2);
    p += cf_s390x_enc_rxy(stub + p, 0x04, 2, 0, 15, CF_S390X_SAVE_AREA);
    p += cf_s390x_enc_rxy(stub + p, 0x71, 3, 0, 15, CF_S390X_SAVE_AREA + 8);
    p += cf_s390x_enc_rsy(stub + p, 0x0D, 4, 2, 0, 3);
    p += cf_s390x_enc_rxy(stub + p, 0x71, 4, 4, 3, 8);
    if (call_off) *call_off = p + 2;
    p += cf_s390x_enc_c0(stub + p, 0x05, 14, ((int32_t)main_off - (int32_t)p) / 2);
    p += cf_s390x_enc_ri(stub + p, 0x09, 1, CF_S390X_SYS_EXIT_GROUP); /* exit_group */
    p += cf_s390x_enc_rr(stub + p, 0x0A, 0, 0);   /* svc 0 */
    return p;
}

void cf_bm_s390x_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    if (g_cf.target_os == CF_OS_ZOS)
        cf_die(0, "s390x: experimental z/OS target only supports object output (-c)");
    uint32_t text_file = S390X_PAGE_SIZE;
    uint32_t text_vaddr = (uint32_t)S390X_TEXT_VADDR;
    uint64_t code_vaddr = (uint64_t)text_vaddr + S390X_STUB_SLOT;
    uint64_t data_vaddr = S390X_DATA_VADDR;
    uint32_t str_base = S390X_STUB_SLOT + code_len;
    uint32_t text_size = str_base + str_len;
    uint32_t data_size = (data_used + 7u) & ~7u;
    if (data_size == 0u) data_size = 8u;

    /* Each PT_LOAD's file offset and virtual address must agree modulo
     * p_align. Keep the two segments on separate pages. */
    uint32_t data_file = (uint32_t)align_up((size_t)text_file + text_size, S390X_PAGE_SIZE);
    if (text_vaddr + (uint64_t)text_size > data_vaddr)
        data_vaddr = align_up((size_t)text_vaddr + text_size, S390X_PAGE_SIZE);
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
    put64(image, &p, S390X_PAGE_SIZE);

    /* PT_LOAD data (R|W). */
    put32(image, &p, 1);
    put32(image, &p, 6);        /* PF_R|PF_W */
    put64(image, &p, data_file);
    put64(image, &p, data_vaddr);
    put64(image, &p, data_vaddr);
    put64(image, &p, data_size);
    put64(image, &p, data_size);
    put64(image, &p, S390X_PAGE_SIZE);

    /* PT_GNU_STACK (non-executable stack). */
    put32(image, &p, 0x6474E551u);
    put32(image, &p, 6);
    put64(image, &p, 0);
    put64(image, &p, 0);
    put64(image, &p, 0);
    put64(image, &p, 0);
    put64(image, &p, 0);
    put64(image, &p, 0x10);

    uint8_t *text = image + text_file;
    cf_s390x_linux_stub(text, S390X_STUB_SLOT + entry_off, S390X_STUB_SLOT + init_off,
                        has_init, NULL);
    if (code_len) memcpy(text + S390X_STUB_SLOT, code, code_len);
    s390x_patch_image(text + S390X_STUB_SLOT, code_len, code_vaddr, data_vaddr);
    if (str_len) memcpy(text + str_base, str_pool, str_len);
    if (data_used) memcpy(image + data_file, g_cf.data_arena, data_used);

    if (!cf_write_file(out_path, image, image_size) || chmod(out_path, 0755) != 0)
        cf_die(0, "cannot write executable '%s': %s", out_path, strerror(errno));
    free(image);
}

/* ------------------------------------------------------------------------- */
/* Relocatable object writer                                                 */
/* ------------------------------------------------------------------------- */
typedef struct {
    const char *name;
    uint64_t value;
    uint32_t size;
    uint16_t shndx;
    uint8_t  info, visibility;
} S390xSym;

typedef struct {
    uint64_t off;
    uint32_t sym;
    uint32_t type;
    int64_t  addend;
} S390xRela;

static void data_store(uint8_t *d, uint32_t cap, uint32_t off, uint64_t val, unsigned width) {
    if (off > cap || width > cap - off) cf_die(0, "s390x: initializer outside .data");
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

/* Keep the OS caller's r14, r2-r5 and r7 above the internal call's save area. */
#define S390X_ZOS_FRAME (CF_S390X_SAVE_AREA + 48u)

static uint32_t zos_main_wrapper(uint8_t *w, uint32_t base, const IPCore *main_core) {
    if (main_core->num_params > 3)
        cf_die(0, "s390x: z/OS main supports at most argc, argv and envp");

    /* LARL is relative to the beginning of the wrapper, not the section.
     * With at most three parameters, the stub fits in S390X_STUB_SLOT. */
    uint32_t p = 6;
    p += cf_s390x_enc_rxy(w + p, 0x04, 15, 0, 15, 0); /* lg r15,0(r15) */
    p += cf_s390x_enc_rxy(w + p, 0x24, 14, 0, 15, CF_S390X_SAVE_AREA);
    for (unsigned r = 2; r <= 5; r++)
        p += cf_s390x_enc_rxy(w + p, 0x24, r, 0, 15, CF_S390X_SAVE_AREA + 8 * (r - 1));
    p += cf_s390x_enc_rxy(w + p, 0x24, 7, 0, 15, CF_S390X_SAVE_AREA + 40);
    p += cf_s390x_enc_rre(w + p, 0x04, 7, 15);   /* r15 may hold the result on return */

    /* r1 points to the parameter addresses. Clear the end-of-list marker
     * before dereferencing each address. main(void) needs no list at all. */
    for (unsigned i = 0; i < main_core->num_params; i++) {
        unsigned r = 2 + i;
        p += cf_s390x_enc_rxy(w + p, 0x04, r, 0, 1, 8 * i);
        p += cf_s390x_enc_rsy(w + p, 0x0D, r, r, 0, 1); /* sllg */
        p += cf_s390x_enc_rsy(w + p, 0x0C, r, r, 0, 1); /* srlg */
        p += cf_s390x_enc_rxy(w + p, i ? 0x04 : 0x14, r, 0, r, 0); /* lg / lgf */
    }
    int32_t disp = ((int32_t)main_core->jit_offset - (int32_t)(base + p)) / 2;
    p += cf_s390x_enc_c0(w + p, 0x05, 14, disp); /* brasl r14,main body */
    p += cf_s390x_enc_rre(w + p, 0x04, 15, 2);   /* lgr r15,r2 */
    for (unsigned r = 2; r <= 5; r++)
        p += cf_s390x_enc_rxy(w + p, 0x04, r, 0, 7, CF_S390X_SAVE_AREA + 8 * (r - 1));
    p += cf_s390x_enc_rxy(w + p, 0x04, 14, 0, 7, CF_S390X_SAVE_AREA);
    p += cf_s390x_enc_rxy(w + p, 0x04, 7, 0, 7, CF_S390X_SAVE_AREA + 40);
    p += cf_s390x_enc_rr(w + p, 0x07, 15, 14); /* br r14 */
    cf_s390x_enc_c0(w, 0x00, 15, (int32_t)align_up(p, 8) / 2); /* larl r15,pool */
    return p;
}

static uint8_t symbol_visibility(uint8_t visibility) {
    switch (visibility) {
    case VIS_HIDDEN: return STV_HIDDEN;
    case VIS_PROTECTED: return STV_PROTECTED;
    case VIS_INTERNAL: return STV_INTERNAL;
    default: return STV_DEFAULT;
    }
}

typedef struct {
    S390xSym *syms;
    uint32_t count, first_global;
    uint32_t *externs;
} S390xSymbols;

/* An earlier 'extern' declaration may have a definition in this unit. */
static uint32_t extern_symbol(S390xSymbols *table, uint32_t id) {
    if (id >= g_cf.extern_count) cf_die(0, "s390x: invalid external reference");
    if (table->externs[id]) return table->externs[id];
    const ExternFn *ef = &g_cf.externs[id];
    const char *name = ef->asm_label ? g_cf.str_pool + ef->asm_label - 1 : ef->name;
    for (uint32_t i = table->first_global; i < table->count; i++)
        if (!strcmp(table->syms[i].name, name))
            return table->externs[id] = i;
    uint32_t sym = table->count++;
    table->syms[sym] = (S390xSym){
        .name = name, .shndx = SHN_UNDEF,
        .info = ELF64_ST_INFO(ef->weak_undefined ? STB_WEAK : STB_GLOBAL,
                              ef->is_var ? STT_OBJECT : STT_FUNC),
        .visibility = symbol_visibility(ef->visibility)
    };
    return table->externs[id] = sym;
}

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

    uint8_t wrapper[S390X_STUB_SLOT];
    uint32_t wrapper_len = 0, wrapper_pool = 0;
    if (zos && g_cf.main_core_id >= 0 && cf_core_has_body(&g_cf.cores[g_cf.main_core_id])) {
        wrapper_len = zos_main_wrapper(wrapper, code_len, &g_cf.cores[g_cf.main_core_id]);
        wrapper_pool = code_len + (uint32_t)align_up(wrapper_len, 8);
        code_len = wrapper_pool + 8;
    }
    uint32_t bss_size = wrapper_len ? S390X_ZOS_STACK : 0u;

    /* Room for the null and four section symbols, an optional wrapper,
     * and at most one symbol per frontend ID. */
    uint32_t ids = g_cf.core_count + g_cf.global_count + g_cf.extern_count;
    S390xSym *syms = calloc(6u + ids, sizeof(*syms));
    uint32_t *core_sym = calloc(ids ? ids : 1, sizeof(*core_sym));
    uint8_t *data_bytes = malloc(data_len ? data_len : 1u);
    if (!syms || !core_sym || !data_bytes) cf_die(0, "s390x: out of memory");
    if (data_len) memcpy(data_bytes, g_cf.data_arena, data_len);
    uint32_t *global_sym = core_sym + g_cf.core_count;
    S390xSymbols table = { .syms = syms, .count = 1, .externs = global_sym + g_cf.global_count };
    const uint16_t sections[] = {S390X_SEC_TEXT, S390X_SEC_RODATA, S390X_SEC_DATA, S390X_SEC_BSS};
    for (unsigned i = 0; i < 4; i++)
        syms[table.count++] = (S390xSym){ .shndx = sections[i], .info = STT_SECTION };

    /* sh_info points to the first non-local symbol, including for files
     * with both static data and exported functions. */
    uint32_t data_align = 8;
    bool has_weak_data = false;
    for (unsigned pass = 0; pass < 2; pass++) {
        if (pass) table.first_global = table.count;
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            const IPCore *core = &g_cf.cores[c];
            if (!cf_core_has_body(core)) continue;
            bool wrapped = wrapper_len && (int32_t)c == g_cf.main_core_id;
            bool local = core->is_static || core->extern_inline || core->is_asm || wrapped;
            if (local != (pass == 0)) continue;
            core_sym[c] = table.count;
            syms[table.count++] = (S390xSym){
                .name = wrapped ? "cf.main.body" : core->name,
                .value = core->jit_offset, .shndx = S390X_SEC_TEXT,
                .info = ELF64_ST_INFO(local ? STB_LOCAL : core->weak ? STB_WEAK : STB_GLOBAL, STT_FUNC),
                .visibility = symbol_visibility(core->visibility)
            };
        }
        for (uint32_t g = 0; g < g_cf.global_count; g++) {
            const GlobalVar *var = &g_cf.globals[g];
            if (var->replacement || (bool)var->is_static != (pass == 0)) continue;
            if (var->alignment > data_align) data_align = var->alignment;
            if (var->weak) has_weak_data = true;
            global_sym[g] = table.count;
            syms[table.count++] = (S390xSym){
                .name = var->name, .value = var->data_off, .size = var->byte_size,
                .shndx = S390X_SEC_DATA,
                .info = ELF64_ST_INFO(var->is_static ? STB_LOCAL : var->weak ? STB_WEAK : STB_GLOBAL,
                                      STT_OBJECT),
                .visibility = symbol_visibility(var->visibility)
            };
        }
    }
    if (wrapper_len) {
        const IPCore *main_core = &g_cf.cores[g_cf.main_core_id];
        syms[table.count++] = (S390xSym){
            .name = "main", .value = g_cf.jit_len, .size = wrapper_len,
            .shndx = S390X_SEC_TEXT,
            .info = ELF64_ST_INFO(main_core->weak ? STB_WEAK : STB_GLOBAL, STT_FUNC),
            .visibility = symbol_visibility(main_core->visibility)
        };
    }

    /* Apply the frontend's global initializers to .data.  Scalar values are
     * byte-swapped for the big-endian file; pointers become R_390_64
     * relocations in .rela.data. */
    uint32_t nfix = cf_s390x_fixup_count();
    S390xRela *relas = calloc(nfix + 1u, sizeof(*relas));
    S390xRela *drelas = calloc(g_cf.global_init_count + 1u, sizeof(*drelas));
    if (!relas || !drelas) cf_die(0, "s390x: out of memory");
    uint32_t ndrelas = 0;
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *init = &g_cf.global_inits[i];
        uint32_t width = cf_mem_width(init->mem_kind);
        uint32_t id = init->sym_id;
        uint32_t off = init->data_off;
        if (off > data_len || width > data_len - off)
            cf_die(0, "s390x: initializer outside .data");
        uint32_t sym = 0;
        int64_t addend = init->val;
        switch (init->sym_kind) {
        case INIT_VALUE:
            data_store(data_bytes, data_len, off, (uint64_t)init->val, width);
            continue;
        case INIT_MASKED_BYTE:
            data_bytes[off] = (uint8_t)((data_bytes[off] & ~id) | init->val);
            continue;
        case INIT_STRING:
            sym = 2u;                                      /* .rodata */
            break;
        case INIT_GLOBAL:
            if (id < g_cf.global_count) sym = global_sym[cf_global_definition(id)];
            break;
        case INIT_CORE:
            if (id < g_cf.core_count) sym = core_sym[id];
            break;
        case INIT_EXTERN:
            sym = extern_symbol(&table, id);
            break;
        case INIT_LABEL:
            sym = 1u;                                      /* .text */
            addend += label_offset(id);
            break;
        }
        if (!sym || width != 8u) cf_die(0, "s390x: invalid pointer initializer");
        /* RELA carries the addend in the relocation, not the data word. */
        memset(data_bytes + off, 0, 8);
        drelas[ndrelas++] = (S390xRela){off, sym, R_390_64, addend};
    }

    /* Build relocations from the emitter's fixups. */
    uint32_t nrelas = 0;
    for (uint32_t i = 0; i < nfix; i++) {
        uint32_t off, kind, target;
        cf_s390x_fixup_get(i, &off, &kind, &target);
        uint32_t sym = 0;
        uint32_t type = R_390_64;
        int64_t addend = 0;
        switch (kind) {
        case CF_S390X_FIX_EXTERN_CALL:
        case CF_S390X_FIX_POOL_EXTERN:
            sym = extern_symbol(&table, target);
            break;
        case CF_S390X_FIX_CORE_CALL:
        case CF_S390X_FIX_POOL_CORE:
            if (target < g_cf.core_count) sym = core_sym[target];
            break;
        case CF_S390X_FIX_POOL_STR:
            sym = 2u;              /* .rodata section symbol */
            addend = target;
            break;
        case CF_S390X_FIX_POOL_GLOB:
            sym = 3u;              /* .data section symbol */
            addend = target;
            /* An overriding strong definition must also redirect this
             * translation unit's own references to a weak object. */
            if (has_weak_data) {
                for (uint32_t g = 0; g < g_cf.global_count; g++) {
                    const GlobalVar *var = &g_cf.globals[g];
                    if (!var->weak || target < var->data_off ||
                        target - var->data_off >= var->byte_size) continue;
                    sym = global_sym[cf_global_definition(g)];
                    addend = target - var->data_off;
                    break;
                }
            }
            break;
        case CF_S390X_FIX_POOL_LABEL:
        case CF_S390X_FIX_POOL_TEXT:
            sym = 1u;              /* .text section symbol */
            addend = kind == CF_S390X_FIX_POOL_LABEL ? label_offset(target) : target;
            break;
        case CF_S390X_FIX_POOL_ZERO:
        case CF_S390X_FIX_RESOLVED:
            continue;
        }
        if (!sym) cf_die(0, "s390x: invalid text fixup %u for target %u", kind, target);
        if (kind == CF_S390X_FIX_EXTERN_CALL || kind == CF_S390X_FIX_CORE_CALL) {
            type = R_390_PLT32DBL;
            addend = 2;
        }
        relas[nrelas++] = (S390xRela){off, sym, type, addend};
    }
    if (wrapper_len) {
        /* The wrapper's literal pool holds the initial stack pointer. */
        relas[nrelas++] = (S390xRela){wrapper_pool, 4u, R_390_64, S390X_ZOS_STACK - S390X_ZOS_FRAME};
    }

    /* Lay out the file. */
    uint32_t nsyms = table.count;
    uint32_t ehdr_size = 64u;
    uint32_t text_off = ehdr_size;
    uint32_t rodata_off = (uint32_t)align_up((size_t)text_off + code_len, 8u);
    uint32_t data_off = (uint32_t)align_up((size_t)rodata_off + str_len, data_align);
    uint32_t rela_off = (uint32_t)align_up((size_t)data_off + data_len, 8u);
    uint32_t rela_data_off = (uint32_t)align_up((size_t)rela_off + (size_t)nrelas * 24u, 8u);
    uint32_t symtab_off = (uint32_t)align_up((size_t)rela_data_off + (size_t)ndrelas * 24u, 8u);
    uint32_t symtab_size = (uint32_t)(nsyms * 24u);

    char shstrtab[256] = {0};
    uint32_t strtab_len = 1, shstr_len = 1;
    for (uint32_t i = 1; i < nsyms; i++)
        if (syms[i].name) strtab_len += (uint32_t)strlen(syms[i].name) + 1;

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
    out[p++] = zos ? 255 : ELFOSABI_NONE; /* ELFOSABI_STANDALONE marks experimental z/OS */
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

    if (g_cf.jit_len) memcpy(out + text_off, g_cf.jit_buf, g_cf.jit_len);
    if (wrapper_len) memcpy(out + text_off + g_cf.jit_len, wrapper, wrapper_len);
    if (str_len) memcpy(out + rodata_off, g_cf.str_pool, str_len);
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
    uint32_t name_pos = 1;
    char *strtab = (char *)out + strtab_off;
    for (uint32_t i = 0; i < nsyms; i++) {
        uint32_t name = syms[i].name ? str_append(strtab, &name_pos, strtab_len, syms[i].name) : 0;
        put32(out, &p, name);
        out[p++] = syms[i].info;
        out[p++] = syms[i].visibility;
        put16(out, &p, syms[i].shndx);
        put64(out, &p, syms[i].value);
        put64(out, &p, syms[i].size);
    }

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
    put64(out, &p, 8);          /* string pool includes wide literals */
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
    put64(out, &p, data_align);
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
    put32(out, &p, table.first_global);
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
    put64(out, &p, align_up(data_off + data_len, 16u));
    put64(out, &p, bss_size);
    put32(out, &p, 0);
    put32(out, &p, 0);
    put64(out, &p, 16);
    put64(out, &p, 0);

    if (!cf_write_file(path, out, total))
        cf_die(0, "cannot write object '%s': %s", path, strerror(errno));
    free(out);
    free(syms);
    free(core_sym);
    free(relas);
    free(drelas);
    free(data_bytes);
    return 0;
}
