/* ============================================================================
 * CFabric - Bare-Metal IA-32 ELF32 Writer (Multiboot1)
 *
 * Bootable directly by QEMU:
 *   qemu-system-i386 -kernel x.elf -nographic -no-reboot \
 *       -device isa-debug-exit,iobase=0xf4,iosize=0x04
 *
 * Layout:
 *   0x00100000 : Multiboot1 header + 32-bit entry stub + compiled code
 *   0x00180000 : string literal pool
 *   0x00400000 : zero-initialized global/static data arena
 *   0x00800000 : top of stack
 *
 * The stub sets esp, clears ebp, calls the optional initializer core and
 * then main()/kmain(), and reports the return value through QEMU's
 * isa-debug-exit port (0xF4) as (value << 1) | 1.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf32Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} Elf32Phdr;

#define SEG_FILE   0x1000u

static void put32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}
static void put16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

void cf_bm_x86_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                        uint32_t entry_off, uint32_t init_off, bool has_init,
                        const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    uint8_t stub[64];
    memset(stub, 0, sizeof(stub));
    uint32_t p = 0;

    /* Multiboot1 header: magic, flags = 0, checksum. */
    uint32_t magic = 0x1BADB002u;
    put32le(stub + p, magic); p += 4;
    put32le(stub + p, 0u);    p += 4;
    put32le(stub + p, (uint32_t)(-(int32_t)magic)); p += 4;

    /* Entry code starts 12 bytes in (e_entry = BM_X86_CODE_BASE + 12). */
    stub[p++] = 0xBC; put32le(stub + p, (uint32_t)BM_X86_STACK_TOP); p += 4; /* mov esp, imm32 */
    stub[p++] = 0x31; stub[p++] = 0xED;                                     /* xor ebp, ebp */
    stub[p++] = 0xFC;                                                      /* cld */

    uint32_t init_call = 0, main_call = 0;
    if (has_init) { stub[p++] = 0xE8; init_call = p; p += 4; }
    stub[p++] = 0xE8; main_call = p; p += 4;                               /* call main */

    stub[p++] = 0xBA; put32le(stub + p, 0xF4u); p += 4;                     /* mov edx, 0xF4 */
    stub[p++] = 0xEF;                                                      /* out dx, eax */
    /* QEMU's isa-debug-exit turns the value into (value << 1) | 1. */
    stub[p++] = 0xFA; stub[p++] = 0xF4;                                     /* cli; hlt */
    stub[p++] = 0xEB; stub[p++] = 0xFD;                                     /* jmp $ */

    uint32_t stub_len = p;
    /* Calls are relative to the end of the 5-byte call instruction. */
    put32le(stub + main_call, (stub_len + entry_off) - (main_call + 4));
    if (has_init) put32le(stub + init_call, (stub_len + init_off) - (init_call + 4));

    uint32_t code_sz = stub_len + code_len;
    if (code_sz > (uint32_t)(BM_X86_STR_BASE - BM_X86_CODE_BASE))
        cf_die(0, "IA-32: code (%u B) overruns the string pool at 0x%llx", code_sz,
               (unsigned long long)BM_X86_STR_BASE);
    if (str_len > (uint32_t)(BM_X86_DATA_BASE - BM_X86_STR_BASE))
        cf_die(0, "IA-32: string pool (%u B) overruns the data arena", str_len);
    if ((uint64_t)data_used > BM_X86_STACK_TOP - BM_X86_DATA_BASE)
        cf_die(0, "IA-32: data arena (%u B) overruns the stack", data_used);

    uint16_t phnum = 1;
    if (str_len)   phnum++;
    if (data_used) phnum++;

    Elf32Ehdr eh;
    memset(&eh, 0, sizeof(eh));
    eh.e_ident[0] = 0x7F; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = 1;    /* ELFCLASS32 */
    eh.e_ident[5] = 1;    /* ELFDATA2LSB */
    eh.e_ident[6] = 1;    /* EV_CURRENT */
    eh.e_type      = 2;   /* ET_EXEC */
    eh.e_machine   = 3;   /* EM_386 */
    eh.e_version   = 1;
    eh.e_entry     = (uint32_t)BM_X86_CODE_BASE + 12u;
    eh.e_phoff     = sizeof(Elf32Ehdr);
    eh.e_ehsize    = sizeof(Elf32Ehdr);
    eh.e_phentsize = sizeof(Elf32Phdr);
    eh.e_phnum     = phnum;

    Elf32Phdr ph[3];
    memset(ph, 0, sizeof(ph));
    uint32_t str_file = (SEG_FILE + code_sz + 15u) & ~15u;
    ph[0].p_type = 1; ph[0].p_offset = SEG_FILE;
    ph[0].p_vaddr = ph[0].p_paddr = (uint32_t)BM_X86_CODE_BASE;
    ph[0].p_filesz = ph[0].p_memsz = code_sz;
    ph[0].p_flags = 7; /* R|W|X */
    ph[0].p_align = 0x1000;
    int idx = 1;
    if (str_len) {
        ph[idx].p_type = 1; ph[idx].p_offset = str_file;
        ph[idx].p_vaddr = ph[idx].p_paddr = (uint32_t)BM_X86_STR_BASE;
        ph[idx].p_filesz = ph[idx].p_memsz = str_len;
        ph[idx].p_flags = 4; /* R */
        ph[idx].p_align = 0x1000;
        idx++;
    }
    if (data_used) {
        ph[idx].p_type = 1; ph[idx].p_offset = str_file + str_len;
        ph[idx].p_vaddr = ph[idx].p_paddr = (uint32_t)BM_X86_DATA_BASE;
        ph[idx].p_filesz = 0;
        ph[idx].p_memsz = data_used;
        ph[idx].p_flags = 6; /* R|W */
        ph[idx].p_align = 0x1000;
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);
    fwrite(&eh, 1, sizeof(eh), fp);
    fwrite(ph, sizeof(ph[0]), phnum, fp);
    cf_write_zeros(fp, SEG_FILE - (sizeof(eh) + phnum * sizeof(ph[0])));
    fwrite(stub, 1, stub_len, fp);
    if (CF_DEBUG) cf_debug_image(fp, BM_X86_CODE_BASE + stub_len);
    if (code_len) fwrite(code, 1, code_len, fp);
    if (str_len) {
        cf_write_zeros(fp, str_file - (SEG_FILE + code_sz));
        fwrite(str_pool, 1, str_len, fp);
    }
    fclose(fp);
}

/* ============================================================================
 * 32-bit MS-DOS (IA-32 protected mode, direct switch, no DPMI host)
 *
 * The MZ image layout starts with a real-mode stub:
 *   stub (0x000..0x77F) | compiled code (0x780..) | strings | data
 * Selector bases are the load-segment linear address, so every compiled
 * absolute address is an offset in this layout. The stub best-effort loads the
 * ROM file named by the first command token (default GAME.GB) into a reserved
 * window, builds the GDT, switches to 32-bit protected mode, and enters the
 * trampoline at 0x700. The trampoline runs __cf_init_globals and main; exit
 * switches back to real mode, restores text mode, prints the boot-info output
 * buffer (if any) and terminates with INT 21h.
 * ============================================================================ */
#include "dos32_stub.inc"

#define DOS32_CODE_OFF    0x780u
#define DOS32_INFO_OFF    0x480u
#define DOS32_INFO_ROM    (DOS32_INFO_OFF + 4u)
#define DOS32_INFO_STACK  (DOS32_INFO_OFF + 12u)
#define DOS32_INFO_INIT   (DOS32_INFO_OFF + 16u)
#define DOS32_INFO_MAIN   (DOS32_INFO_OFF + 20u)
#define DOS32_STACK_SIZE  0x8000u

void cf_bm_x86_dos32_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    const uint32_t code_base = DOS32_CODE_OFF;
    uint32_t str_base  = (code_base + code_len + 15u) & ~15u;
    uint32_t data_base = (str_base + str_len + 15u) & ~15u;
    uint32_t image_end = data_base + data_used;
    uint32_t rom_off = (image_end + 15u) & ~15u;
    const uint32_t rom_cap = 0x10000u;
    uint32_t stack_base = (rom_off + rom_cap + 15u) & ~15u;
    uint32_t stack_top = stack_base + DOS32_STACK_SIZE;
    if ((uint64_t)stack_top > 0x90000ull)
        cf_die(0, "dos32: image (%u bytes) + ROM window + stack exceeds conventional DOS memory", image_end);
    uint32_t module_paras = (image_end + 15u) / 16u;
    uint32_t min_alloc = (stack_top - module_paras * 16u + 15u) / 16u;

    uint8_t *image = (uint8_t *)calloc(1, image_end);
    if (!image) cf_die(0, "dos32: out of memory for image");
    memcpy(image, s_dos32_stub, sizeof(s_dos32_stub));
    if (code_len) memcpy(image + code_base, code, code_len);
    if (str_len)  memcpy(image + str_base, str_pool, str_len);
    if (data_used && g_cf.data_arena)
        memcpy(image + data_base, g_cf.data_arena, data_used);

    cf_x86_dos32_patch(image + code_base, code_base, str_base, data_base);
    put32le(image + DOS32_INFO_ROM, rom_off);
    put32le(image + DOS32_INFO_STACK, stack_top);
    put32le(image + DOS32_INFO_INIT, has_init ? code_base + init_off : 0u);
    put32le(image + DOS32_INFO_MAIN, code_base + entry_off);

    uint32_t total = 32u + image_end;
    uint8_t hdr[32];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'M'; hdr[1] = 'Z';
    put16le(hdr + 2,  (uint16_t)(total % 512u));
    put16le(hdr + 4,  (uint16_t)((total + 511u) / 512u));
    put16le(hdr + 6,  0u);                     /* relocation count */
    put16le(hdr + 8,  2u);                     /* header paragraphs (32 bytes) */
    put16le(hdr + 10, (uint16_t)min_alloc);    /* min extra paragraphs: ROM + stack */
    put16le(hdr + 12, 0xFFFFu);                /* max extra paragraphs */
    put16le(hdr + 14, 0u);                     /* SS = load segment */
    put16le(hdr + 16, 0x06F0u);                /* SP (real-mode stub stack) */
    put16le(hdr + 18, 0u);                     /* checksum */
    put16le(hdr + 20, 0u);                     /* IP */
    put16le(hdr + 22, 0u);                     /* CS = load segment */
    put16le(hdr + 24, 0x1Cu);                  /* relocation table offset */
    put16le(hdr + 26, 0u);

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(image); cf_die(0, "cannot open '%s': %s", out_path, strerror(errno)); }
    bool ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
    if (ok) ok = fwrite(image, 1, image_end, f) == image_end;
    if (fclose(f) != 0) ok = false;
    free(image);
    if (!ok) cf_die(0, "failed writing dos32 image '%s'", out_path);
}
