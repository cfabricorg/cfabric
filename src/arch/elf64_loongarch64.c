/* LA64 little-endian ELF. QEMU virt starts in direct address mode.
 * Keep text and the writable arena in separate 64 KiB-aligned segments. */
#include "loongarch64.h"
#include "cf_elf.h"
#include "util.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { BASE = 0x200000, PAGE = 65536, STACK = 0x7000000, START = 64 };
typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} LaPhdr;

static Elf64_Ehdr header(unsigned type) {
    return (Elf64_Ehdr){
        .e_ident = {0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB, EV_CURRENT},
        .e_type = type, .e_machine = 258, .e_version = EV_CURRENT,
        .e_flags = 0x43, /* object ABI v1, double-float */
        .e_ehsize = sizeof(Elf64_Ehdr)
    };
}

static void startup(uint32_t *boot, bool linux_image) {
    unsigned i = 0;
    if (!linux_image) {
        boot[i++] = la_hi(LA_LU12I_W, 3, STACK >> 12);
        boot[i++] = la_ins(LA_ADDI_D, 12, 0, 1);
        boot[i++] = 0x0400082c; /* csrwr r12, CSR.EUEN enables FP */
    }
    if (g_cf.init_core_id >= 0) {
        unsigned dest = START + g_cf.cores[g_cf.init_core_id].jit_offset;
        boot[i] = la_jump(LA_BL, dest / 4 - i);
        i++;
    }
    if (linux_image) {
        boot[i++] = la_ins(LA_LD_D, 4, 3, 0);
        boot[i++] = la_ins(LA_ADDI_D, 5, 3, 8);
    } else {
        boot[i++] = la_ins(LA_OR, 4, 0, 0);
        boot[i++] = la_ins(LA_OR, 5, 0, 0);
    }
    unsigned main_off = START + g_cf.cores[g_cf.main_core_id].jit_offset;
    boot[i] = la_jump(LA_BL, main_off / 4 - i);
    i++;
    if (linux_image) {
        boot[i++] = la_ins(LA_ADDI_D, 11, 0, 93); /* exit(a0) */
        boot[i++] = LA_SYSCALL;
    }
    boot[i] = LA_B; /* park with the return value in a0 */
}

void cf_la_write_image(const char *path) {
    bool linux_image = g_cf.la_linux;
    if (g_cf.main_core_id < 0) cf_die(0, "LoongArch64 requires main() or kmain()");
    unsigned strings = START + g_cf.jit_len;
    unsigned size = strings + g_cf.str_used;
    unsigned data = (size + PAGE - 1) & ~(PAGE - 1);
    if ((uint64_t)BASE + data + g_cf.data_used >= STACK)
        cf_die(0, "LoongArch64 image exceeds low memory");
    uint8_t *file = calloc(1, PAGE + data);
    if (!file) cf_die(0, "LoongArch64: cannot allocate image");
    Elf64_Ehdr *eh = (Elf64_Ehdr *)file;
    *eh = header(2);
    eh->e_entry = BASE;
    eh->e_phoff = sizeof(*eh);
    eh->e_phentsize = sizeof(LaPhdr);
    eh->e_phnum = g_cf.data_used ? 2 : 1;
    LaPhdr *ph = (LaPhdr *)(eh + 1);
    ph[0] = (LaPhdr){1, 5, PAGE, BASE, BASE, size, size, PAGE};
    ph[1] = (LaPhdr){1, 6, PAGE + data, BASE + data, BASE + data, 0, g_cf.data_used, PAGE};
    uint8_t *text = file + PAGE + START;
    startup((uint32_t *)(file + PAGE), linux_image);
    memcpy(text, g_cf.jit_buf, g_cf.jit_len);
    if (g_cf.str_used) memcpy(file + PAGE + strings, g_cf.str_pool, g_cf.str_used);
    for (unsigned i = 0; i < cf_la_count; i++) {
        LaRef f = cf_la_refs[i];
        unsigned addr, pc = START + f.offset;
        uint32_t *out = (uint32_t *)(text + f.offset);
        if (f.kind == LA_EXTERNAL || f.kind == LA_EXTERNAL_CALL)
            cf_die(0, "LoongArch64: unresolved '%s'", g_cf.externs[f.target].name);
        if (f.kind == LA_GLOBAL) addr = data + f.target;
        else if (f.kind == LA_STRING) addr = strings + f.target;
        else {
            if (f.target >= g_cf.core_count || !cf_core_has_body(&g_cf.cores[f.target]))
                cf_die(0, "LoongArch64: undefined function");
            addr = START + g_cf.cores[f.target].jit_offset;
        }
        if (f.kind == LA_CALL) {
            *out = la_jump(LA_BL, ((int32_t)addr - (int32_t)pc) / 4);
        } else {
            /* PCALAU12I clears the bottom 12 PC bits. Round the target
             * up when the signed low immediate is negative. */
            out[0] = la_hi(LA_PCALAU12I, 12, ((addr + 2048) >> 12) - (pc >> 12));
            out[1] = la_ins(LA_ADDI_D, 12, 12, addr);
        }
    }
    bool ok = cf_write_file(path, file, PAGE + data);
    free(file);
    if (!ok || (linux_image && chmod(path, 0755)))
        cf_die(0, "cannot write LoongArch64 image '%s'", path);
}

/* ELF relocatable output. Section and symbol names share one string table. */
enum { TEXT = 1, RODATA, DATA, REL_TEXT, REL_DATA, SYMTAB, STRTAB, SECTIONS };
enum { LARCH_64 = 2, LARCH_B26 = 66, LARCH_PCALA_HI20 = 71, LARCH_PCALA_LO12 = 72 };

typedef struct {
    char *strings;
    Elf64_Sym *symbols;
    unsigned count, used;
    unsigned cores[MAX_CORES], globals[MAX_GLOBALS], externs[MAX_EXTERNS];
} LaSymbols;

static unsigned string(LaSymbols *t, const char *name) {
    unsigned off = t->used;
    size_t len = strlen(name) + 1;
    memcpy(t->strings + off, name, len);
    t->used += len;
    return off;
}

static unsigned symbol(LaSymbols *t, const char *name, unsigned section,
                       unsigned offset, unsigned size, unsigned type,
                       bool local, bool weak, unsigned visibility) {
    unsigned bind = local ? STB_LOCAL : weak ? STB_WEAK : STB_GLOBAL;
    unsigned index = t->count++;
    t->symbols[index] = (Elf64_Sym){
        .st_name = name ? string(t, name) : 0, .st_value = offset, .st_size = size,
        .st_shndx = section, .st_info = ELF64_ST_INFO(bind, type),
        .st_other = visibility == VIS_HIDDEN ? STV_HIDDEN :
                    visibility == VIS_INTERNAL ? STV_INTERNAL :
                    visibility == VIS_PROTECTED ? STV_PROTECTED : STV_DEFAULT
    };
    return index;
}

static unsigned external(LaSymbols *t, unsigned id) {
    if (id >= g_cf.extern_count) cf_die(0, "LoongArch64: invalid external");
    if (!t->externs[id]) {
        const ExternFn *e = &g_cf.externs[id];
        t->externs[id] = symbol(t, e->name, SHN_UNDEF, 0, 0, STT_NOTYPE,
                                false, e->weak, e->visibility);
    }
    return t->externs[id];
}

static unsigned init_data(LaSymbols *t, uint8_t *bytes, Elf64_Rela *rel) {
    unsigned count = 0;
    for (unsigned i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *g = &g_cf.global_inits[i];
        unsigned w = cf_mem_width(g->mem_kind), off = g->data_off, id = g->sym_id;
        if (off > g_cf.data_used || w > g_cf.data_used - off || g->pc_rel)
            cf_die(0, "LoongArch64: invalid global initializer");
        unsigned sym = 0;
        switch (g->sym_kind) {
        case INIT_VALUE: memcpy(bytes + off, &g->val, w); continue;
        case INIT_MASKED_BYTE: bytes[off] = (bytes[off] & ~id) | g->val; continue;
        case INIT_STRING: sym = RODATA; break;
        case INIT_CORE: if (id < g_cf.core_count) sym = t->cores[id]; break;
        case INIT_GLOBAL:
            if (id < g_cf.global_count) sym = t->globals[cf_global_definition(id)];
            break;
        case INIT_EXTERN: sym = external(t, id); break;
        }
        if (!sym || w != 8) cf_die(0, "LoongArch64: unsupported pointer initializer");
        rel[count++] = (Elf64_Rela){off, ELF64_R_INFO(sym, LARCH_64), g->val};
    }
    return count;
}

static unsigned relocate_text(LaSymbols *t, Elf64_Rela *rel) {
    unsigned count = 0;
    for (unsigned i = 0; i < cf_la_count; i++) {
        LaRef f = cf_la_refs[i];
        unsigned sym = 0, addend = 0;
        switch (f.kind) {
        case LA_STRING: sym = RODATA; addend = f.target; break;
        case LA_GLOBAL: sym = DATA; addend = f.target; break;
        case LA_EXTERNAL: case LA_EXTERNAL_CALL: sym = external(t, f.target); break;
        case LA_CALL: case LA_FUNCTION:
            if (f.target < g_cf.core_count) sym = t->cores[f.target];
            break;
        default: break;
        }
        if (!sym) cf_die(0, "LoongArch64: unknown relocation target");
        if (f.kind == LA_CALL || f.kind == LA_EXTERNAL_CALL) {
            rel[count++] = (Elf64_Rela){f.offset, ELF64_R_INFO(sym, LARCH_B26), 0};
        } else {
            rel[count++] = (Elf64_Rela){f.offset, ELF64_R_INFO(sym, LARCH_PCALA_HI20), addend};
            rel[count++] = (Elf64_Rela){f.offset + 4, ELF64_R_INFO(sym, LARCH_PCALA_LO12), addend};
        }
    }
    return count;
}

int cf_la_write_object(const char *path) {
    unsigned limit = 4 + g_cf.core_count + g_cf.global_count + g_cf.extern_count;
    LaSymbols *t = calloc(1, sizeof(*t));
    if (!t) cf_die(0, "LoongArch64: cannot allocate symbol table");
    t->strings = calloc(1, 128 + (size_t)limit * CF_IDENT_SIZE);
    t->symbols = calloc(limit, sizeof(Elf64_Sym));
    uint8_t *data = calloc(g_cf.data_used + 1, 1);
    Elf64_Rela *tr = calloc(2 * cf_la_count + 1, sizeof(*tr));
    Elf64_Rela *dr = calloc(g_cf.global_init_count + 1, sizeof(*dr));
    if (!t->strings || !t->symbols || !data || !tr || !dr)
        cf_die(0, "LoongArch64: cannot allocate ELF sections");
    t->count = t->used = 1;
    for (unsigned i = TEXT; i <= DATA; i++)
        symbol(t, NULL, i, 0, 0, STT_SECTION, true, false, 0);
    unsigned first_global = 0, align = 16;
    for (unsigned pass = 0; pass < 2; pass++) {
        if (pass) first_global = t->count;
        for (unsigned i = 0; i < g_cf.core_count; i++) {
            const IPCore *c = &g_cf.cores[i];
            bool local = c->is_static || c->extern_inline;
            if (!cf_core_has_body(c) || local != (pass == 0)) continue;
            t->cores[i] = symbol(t, c->name, TEXT, c->jit_offset, 0, STT_FUNC,
                                 local, c->weak, c->visibility);
        }
        for (unsigned i = 0; i < g_cf.global_count; i++) {
            const GlobalVar *g = &g_cf.globals[i];
            if (g->replacement || (bool)g->is_static != (pass == 0)) continue;
            if (g->alignment > align) align = g->alignment;
            t->globals[i] = symbol(t, g->name, DATA, g->data_off, g->byte_size, STT_OBJECT,
                                   g->is_static, g->weak, g->visibility);
        }
    }

    unsigned nt = relocate_text(t, tr), nd = init_data(t, data, dr);
    Elf64_Shdr sh[SECTIONS] = {0};
    const char *names[] = {"", ".text", ".rodata", ".data", ".rela.text", ".rela.data", ".symtab", ".strtab"};
    const void *contents[] = {NULL, g_cf.jit_buf, g_cf.str_pool, data, tr, dr, t->symbols, t->strings};
    sh[TEXT].sh_size = g_cf.jit_len;
    sh[RODATA].sh_size = g_cf.str_used;
    sh[DATA].sh_size = g_cf.data_used;
    sh[REL_TEXT].sh_size = nt * sizeof(*tr);
    sh[REL_DATA].sh_size = nd * sizeof(*dr);
    sh[SYMTAB].sh_size = t->count * sizeof(Elf64_Sym);
    size_t total = sizeof(Elf64_Ehdr) + sizeof(sh);
    for (unsigned i = 1; i < SECTIONS; i++) {
        Elf64_Shdr *s = &sh[i];
        s->sh_name = string(t, names[i]);
        s->sh_addralign = i == DATA ? align : i == STRTAB ? 1 : 8;
        if (i <= DATA) {
            s->sh_type = SHT_PROGBITS;
            s->sh_flags = SHF_ALLOC | (i == DATA ? SHF_WRITE : i == TEXT ? SHF_EXECINSTR : 0);
        } else if (i == REL_TEXT || i == REL_DATA) {
            s->sh_type = SHT_RELA;
            s->sh_flags = SHF_INFO_LINK;
            s->sh_link = SYMTAB;
            s->sh_info = i == REL_TEXT ? TEXT : DATA;
            s->sh_entsize = sizeof(Elf64_Rela);
        } else if (i == SYMTAB) {
            s->sh_type = SHT_SYMTAB;
            s->sh_link = STRTAB;
            s->sh_info = first_global;
            s->sh_entsize = sizeof(Elf64_Sym);
        } else {
            s->sh_type = SHT_STRTAB;
            s->sh_size = t->used;
        }
        s->sh_offset = (total + s->sh_addralign - 1) & -s->sh_addralign;
        total = s->sh_offset + s->sh_size;
    }
    uint8_t *file = calloc(1, total);
    if (!file) cf_die(0, "LoongArch64: cannot allocate object");
    Elf64_Ehdr *eh = (Elf64_Ehdr *)file;
    *eh = header(ET_REL);
    eh->e_shoff = sizeof(*eh);
    eh->e_shnum = SECTIONS;
    eh->e_shentsize = sizeof(*sh);
    eh->e_shstrndx = STRTAB;
    memcpy(file + eh->e_shoff, sh, sizeof(sh));
    for (unsigned i = 1; i < SECTIONS; i++)
        if (sh[i].sh_size) memcpy(file + sh[i].sh_offset, contents[i], sh[i].sh_size);
    bool ok = cf_write_file(path, file, total);
    free(file);
    free(dr);
    free(tr);
    free(data);
    free(t->symbols);
    free(t->strings);
    free(t);
    if (!ok) cf_die(0, "cannot write LoongArch64 object '%s'", path);
    return 0;
}
