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

void cf_la_write_image(const char *path, bool linux_image) {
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
