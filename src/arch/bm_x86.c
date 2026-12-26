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

/* DOS32 uses load-relative addresses. Keep the published boot block at
 * 0x480 even for small programs that fit entirely below it. */
#include "dos32_stub.inc"

const uint8_t *cf_dos32_wrapper(bool line, uint32_t *len) {
    *len = line ? sizeof(dos32_stub_puts) : sizeof(dos32_stub_putchar);
    return line ? dos32_stub_puts : dos32_stub_putchar;
}

static uint32_t dos_startup(uint8_t *stub) {
    uint32_t used = 0;
#define APPEND(fragment) do { \
    memcpy(stub + used, dos32_stub_##fragment, sizeof(dos32_stub_##fragment)); \
    used += sizeof(dos32_stub_##fragment); \
} while (0)
    APPEND(core);
    if (g_cf.dos_preload[0]) APPEND(preload);
    if (g_cf.dos_vga13) APPEND(video);
    APPEND(enter);
    put16le(stub + DOS_RETURN_FAR + 1, (uint16_t)used);
    APPEND(real_exit);
    if (g_cf.dos_vga13) APPEND(restore);
    APPEND(terminate);
#undef APPEND
    return used;
}

void cf_bm_x86_dos32_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    uint8_t stub[DOS_INFO];
    uint32_t stub_len = dos_startup(stub);
    bool preload = g_cf.dos_preload[0] != 0;
    /* DOS does not zero memory beyond the last loaded paragraph. Install
     * REP STOSB only if it saves more space than the initializer costs. */
    uint32_t stored = data_used;
    while (stored && !g_cf.data_arena[stored - 1]) --stored;
    uint32_t zero_len = sizeof(dos32_stub_zero_fill) + (has_init ? 5 : 1);
    if (data_used - stored <= zero_len) stored = data_used;
    uint32_t zero_off = stub_len;
    if (stored < data_used) stub_len += zero_len;

    uint32_t after_info = DOS_FILENAME + (preload ? sizeof(g_cf.dos_preload) : 0);
    uint32_t code_base = (preload || stub_len + code_len + str_len > DOS_INFO)
                       ? after_info : stub_len;
    uint32_t str_base = code_base + code_len;
    uint32_t data_base = (str_base + str_len + 15u) & ~15u;
    if (data_base < after_info && data_base + data_used > DOS_INFO) data_base = after_info;
    uint32_t image_end = stored ? data_base + stored : str_base + str_len;
    image_end = ((image_end + 32u + 511u) & ~511u) - 32u;
    uint32_t free_off = (data_base + data_used + 15u) & ~15u;
    if (free_off < image_end) free_off = image_end;
    if (free_off < after_info) free_off = after_info;
    uint32_t stack_base = free_off + (preload ? 0x10000u : 0);
    if (g_cf.dos_stack_bytes > 0x90000u) cf_die(0, "dos32: stack too large");
    uint32_t stack_bytes = ((uint32_t)g_cf.dos_stack_bytes + 15u) & ~15u;
    if (stack_bytes < DOS_STACK_SIZE) stack_bytes = DOS_STACK_SIZE;
    uint32_t stack_top = stack_base + stack_bytes;
    if (stack_top > 0x90000u)
        cf_die(0, "dos32: image and stack require %u bytes of conventional memory", stack_top);

    uint32_t init_addr = has_init ? code_base + init_off : 0;
    if (stored < data_used) {
        memcpy(stub + zero_off, dos32_stub_zero_fill, sizeof(dos32_stub_zero_fill));
        put32le(stub + zero_off + 1, data_base + stored);
        put32le(stub + zero_off + 6, data_used - stored);
        uint32_t tail = zero_off + sizeof(dos32_stub_zero_fill);
        if (has_init) {
            stub[tail] = 0xe9; /* jmp init */
            put32le(stub + tail + 1, init_addr - (tail + 5));
        } else stub[tail] = 0xc3; /* ret */
        init_addr = zero_off;
    }

    uint8_t *image = calloc(1, image_end);
    if (!image) cf_die(0, "dos32: out of memory for image");
    memcpy(image, stub, stub_len);
    if (preload) {
        memcpy(image + DOS_FILENAME, g_cf.dos_preload, strlen(g_cf.dos_preload) + 1);
        put32le(image + DOS_LAYOUT, free_off);
    }
    put32le(image + DOS_LAYOUT + 8, stack_top);
    put32le(image + DOS_LAYOUT + 12, init_addr);
    put32le(image + DOS_LAYOUT + 16, code_base + entry_off);
    memcpy(image + code_base, code, code_len);
    if (str_len) memcpy(image + str_base, str_pool, str_len);
    if (stored) memcpy(image + data_base, g_cf.data_arena, stored);
    cf_x86_dos32_patch(image + code_base, code_base, str_base, data_base);

    /* The real and protected modes use the same stack, never concurrently. */
    uint16_t extra = (uint16_t)(stack_top / 16 - (image_end + 15) / 16);
    FILE *f = fopen(out_path, "wb");
    if (!f) { free(image); cf_die(0, "cannot open '%s': %s", out_path, strerror(errno)); }
    bool ok = cf_write_mz_header(f, image_end, extra, (stack_top - DOS_STACK_SIZE) / 16, DOS_STACK_SIZE);
    if (ok) ok = fwrite(image, 1, image_end, f) == image_end;
    if (fclose(f) != 0) ok = false;
    free(image);
    if (!ok) cf_die(0, "failed writing dos32 image '%s'", out_path);
}
