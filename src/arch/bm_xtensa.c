/* ============================================================================
 * CFabric — Bare-Metal Xtensa (ESP32/S2/S3) ELF32 Writer
 *
 * Bootable under QEMU's known-good Xtensa simulator:
 *   qemu-system-xtensa -M sim -cpu dc232b -semihosting -nographic -kernel x.elf
 *
 * Memory map (dc232b: RAM window 0xD0000000, reset ROM 0xFE000000):
 *   0xFE000000 : reset stub: jump over a literal, l32r the entry, jx
 *   0xD0001000 : 32-byte entry stub: set sp, call main (via a literal pool),
 *                move the return value to a3, simcall(SYS_exit)
 *   0xD0001020 : compiled code + per-core literal pools
 *   0xD0080000 : string literal pool
 *   0xD0100000 : zero-initialized global/static data arena
 *   0xD7FFFFF0 : top of stack
 *
 * The reset vector is ROM, so the CPU always starts at 0xFE000000 regardless
 * of the ELF entry point; the stub is what reaches the compiled code.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "util.h"
#include "xtensa_enc.h"
#include "xtensa_layout.h"

#include <stdio.h>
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

#define SEG_ROM_FILE   0x1000u
#define SEG_CODE_FILE  0x2000u

static void put32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

void cf_bm_xtensa_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                            uint32_t entry_off, uint32_t init_off, bool has_init,
                            const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    const XtLayout layout = xt_layout();
    const bool sim = layout.entry == BM_XTENSA_CODE_BASE;
    (void)init_off;
    if (has_init)
        cf_die(0, "Xtensa: global initializers are not implemented yet");

    /* --- Reset stub at 0xFE000000 -----------------------------------------
     *   0x00: j +8
     *   0x03: pad
     *   0x04: .word entry stub (0xD0001000)
     *   0x08: l32r a2, -1
     *   0x0B: jx a2
     */
    uint8_t rom[16];
    memset(rom, 0, sizeof(rom));
    {
        uint32_t p = 0;
        xt_put24(rom, &p, xt_j(1));          /* target = 0xFE000008 */
        p = 3;
        put32le(rom + 4, (uint32_t)layout.entry);
        p = 8;
        xt_put24(rom, &p, xt_l32r(2, -1));   /* literal at 0xFE000004 */
        xt_put24(rom, &p, xt_jx(2));
    }

    /* --- Entry stub at 0xD0001000 -----------------------------------------
     *   0x00: j +12
     *   0x03: pad
     *   0x04: .word main
     *   0x08: .word stack top
     *   0x0C: l32r a1, -1   ; stack
     *   0x0F: l32r a2, -3   ; main
     *   0x12: callx0 a2
     *   0x15: mov a3, a2
     *   0x18: movi a2, 1    ; SYS_exit
     *   0x1B: simcall
     *   0x1E: nop.n
     */
    uint8_t entry[32];
    memset(entry, 0, sizeof(entry));
    {
        uint32_t main_addr = (uint32_t)(layout.entry + 32u) + entry_off;
        uint32_t p = 0;
        xt_put24(entry, &p, xt_j(2));        /* target = 0xD000100C */
        p = 4;
        put32le(entry + 4, main_addr);
        put32le(entry + 8, (uint32_t)layout.stack);
        p = 0x0C;
        xt_put24(entry, &p, xt_l32r(1, -1)); /* literal at 0xD0001008 */
        xt_put24(entry, &p, xt_l32r(2, -3)); /* literal at 0xD0001004 */
        xt_put24(entry, &p, xt_callx0(2));
        if (!sim) {
            /* No semihosting on the device. Park if main returns. */
            xt_put24(entry, &p, xt_j(-1));
        } else {
            xt_put24(entry, &p, xt_mov(3, 2));
            xt_put24(entry, &p, xt_movi(2, 1));
            xt_put24(entry, &p, xt_simcall());
        }
        xt_put16(entry, &p, xt_nop_n());
        if (p > sizeof(entry))
            cf_die(0, "Xtensa: entry stub is %u bytes, expected %u", p, (unsigned)sizeof(entry));
    }

    uint32_t code_sz = (uint32_t)sizeof(entry) + code_len;
    if (code_sz > (uint32_t)(layout.code_limit - layout.entry))
        cf_die(0, "Xtensa: code (%u B) exceeds the code limit at 0x%llx", code_sz,
               (unsigned long long)layout.code_limit);
    if (str_len > (uint32_t)(layout.data - layout.strings))
        cf_die(0, "Xtensa: string pool (%u B) overruns the data arena", str_len);
    if ((uint64_t)data_used > layout.stack - layout.data - 8192u)
        cf_die(0, "Xtensa: data arena (%u B) overruns the stack", data_used);

    uint32_t str_off = (SEG_CODE_FILE + code_sz + 4095u) & ~4095u;
    uint16_t phnum = sim ? 2 : 1;
    if (str_len)   phnum++;
    if (data_used) phnum++;

    Elf32Ehdr eh;
    memset(&eh, 0, sizeof(eh));
    eh.e_ident[0] = 0x7F; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = 1;    /* ELFCLASS32 */
    eh.e_ident[5] = 1;    /* ELFDATA2LSB */
    eh.e_ident[6] = 1;    /* EV_CURRENT */
    eh.e_type      = 2;   /* ET_EXEC */
    eh.e_machine   = 94;  /* EM_XTENSA */
    eh.e_version   = 1;
    eh.e_entry     = sim ? (uint32_t)BM_XTENSA_ROM_BASE : layout.entry;
    eh.e_phoff     = sizeof(Elf32Ehdr);
    eh.e_flags     = 0x300; /* matches xtensa-esp-elf for the call0 profile */
    eh.e_ehsize    = sizeof(Elf32Ehdr);
    eh.e_phentsize = sizeof(Elf32Phdr);
    eh.e_phnum     = phnum;

    Elf32Phdr ph[4];
    memset(ph, 0, sizeof(ph));
    ph[0].p_type = 1; ph[0].p_offset = SEG_ROM_FILE;
    ph[0].p_vaddr = ph[0].p_paddr = (uint32_t)BM_XTENSA_ROM_BASE;
    ph[0].p_filesz = ph[0].p_memsz = (uint32_t)sizeof(rom);
    ph[0].p_flags = 5;   /* R|X */
    ph[0].p_align = 0x1000;

    ph[1].p_type = 1; ph[1].p_offset = SEG_CODE_FILE;
    ph[1].p_vaddr = ph[1].p_paddr = (uint32_t)layout.entry;
    ph[1].p_filesz = ph[1].p_memsz = code_sz;
    ph[1].p_flags = 7;   /* R|W|X */
    ph[1].p_align = 0x1000;

    int idx = 2;
    if (str_len) {
        ph[idx].p_type = 1; ph[idx].p_offset = str_off;
        ph[idx].p_vaddr = ph[idx].p_paddr = (uint32_t)layout.strings;
        ph[idx].p_filesz = ph[idx].p_memsz = str_len;
        ph[idx].p_flags = 4; /* R */
        ph[idx].p_align = 0x1000;
        idx++;
    }
    if (data_used) {
        ph[idx].p_type = 1; ph[idx].p_offset = 0;
        ph[idx].p_vaddr = ph[idx].p_paddr = (uint32_t)layout.data;
        ph[idx].p_filesz = 0;
        ph[idx].p_memsz = data_used;
        ph[idx].p_flags = 6; /* R|W */
        ph[idx].p_align = 0x1000;
        idx++;
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) cf_die(0, "cannot open output file '%s'", out_path);

    fwrite(&eh, 1, sizeof(eh), fp);
    fwrite(ph + (sim ? 0 : 1), sizeof(ph[0]), phnum, fp);

    cf_write_zeros(fp, SEG_ROM_FILE - (sizeof(eh) + phnum * sizeof(ph[0])));
    if (sim) fwrite(rom, 1, sizeof(rom), fp);
    cf_write_zeros(fp, SEG_CODE_FILE - (SEG_ROM_FILE + (sim ? sizeof(rom) : 0)));
    fwrite(entry, 1, sizeof(entry), fp);
    if (CF_DEBUG) cf_debug_image(fp, (layout.entry + 32u));
    if (code_len) fwrite(code, 1, code_len, fp);

    if (str_len) {
        uint32_t code_end = SEG_CODE_FILE + code_sz;
        if (code_end < str_off) cf_write_zeros(fp, str_off - code_end);
        fwrite(str_pool, 1, str_len, fp);
    }
    fclose(fp);
}
