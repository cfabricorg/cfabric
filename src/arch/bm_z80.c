/* ============================================================================
 * CFabric — Z80 binary emitter: CP/M .COM, ZX Spectrum .SNA, MSX1 .ROM
 * ============================================================================ */
#include "cfabric_ir.h"
#include "z80_enc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CPM_ORG 0x0100u

static bool ends_with(const char *s, const char *suf) {
    size_t sl = strlen(s), xl = strlen(suf);
    return sl >= xl && strcmp(s + sl - xl, suf) == 0;
}

static void write_sna(const char *out_path, const uint8_t *code, uint32_t code_len,
                      uint32_t entry_off, const uint8_t *str_pool, uint32_t str_len) {
    /* 48K .SNA: 27-byte header + 49152 bytes RAM (0x4000..0xFFFF) */
    uint8_t hdr[27];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 0x3fu;                 /* I */
    hdr[19] = 0x01u;                /* IFF2 = 1 (EI) */
    hdr[23] = 0x00u; hdr[24] = 0xffu; /* SP = 0xFF00 */
    hdr[25] = 0x01u;                /* IM 1 */
    hdr[26] = 0x00u;                /* border = black */

    uint8_t *ram = (uint8_t *)calloc(1, 49152u);
    if (!ram) cf_die(0, "out of memory for .SNA");

    /* Copy code at 0x8000 (offset 0x4000 in 48K RAM) */
    if (code_len > 0 && 0x4000u + code_len <= 49152u)
        memcpy(ram + 0x4000u, code, code_len);
    if (str_len > 0 && 0x4000u + code_len + str_len <= 49152u)
        memcpy(ram + 0x4000u + code_len, str_pool, str_len);

    /* Stack at 0xFF00 (ram + 0xBF00): return address 0x8000 + entry_off, then 0xFFFE (HALT) */
    uint16_t start_pc = (uint16_t)(0x8000u + entry_off);
    ram[0xbf00u] = (uint8_t)(start_pc & 0xffu);
    ram[0xbf01u] = (uint8_t)(start_pc >> 8);
    ram[0xbf02u] = 0xfeu;
    ram[0xbf03u] = 0xffu;
    ram[0xbffeu] = 0x76u; /* HALT */
    ram[0xbfffu] = 0x18u; /* JR -2 (infinite halt) */

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(ram); cf_die(0, "cannot open '%s'", out_path); }
    fwrite(hdr, 1, sizeof(hdr), f);
    fwrite(ram, 1, 49152u, f);
    fclose(f);
    free(ram);
}

static void write_msx_rom(const char *out_path, const uint8_t *code, uint32_t code_len,
                          uint32_t entry_off, const uint8_t *str_pool, uint32_t str_len) {
    /* 16KB MSX1 cartridge ROM at 0x4000..0x7FFF */
    uint8_t *rom = (uint8_t *)calloc(1, 16384u);
    if (!rom) cf_die(0, "out of memory for .ROM");

    /* MSX ROM header: "AB", INIT=0x400A, stub at 0x400A sets SP=0xF380, CALLs main, HALT */
    rom[0] = 'A'; rom[1] = 'B';
    rom[2] = 0x0au; rom[3] = 0x40u; /* INIT = 0x400A */

    Z80Buf b = { rom + 0x0au, 0, 7 };
    z80_di(&b);
    z80_ld_rr_nn(&b, Z80_RP_SP, 0xf380u);
    z80_call(&b, (uint16_t)(0x4011u + entry_off));
    rom[0x0au + 7] = 0x76u; /* HALT */

    if (code_len > 0 && 0x11u + code_len <= 16384u)
        memcpy(rom + 0x11u, code, code_len);
    if (str_len > 0 && 0x11u + code_len + str_len <= 16384u)
        memcpy(rom + 0x11u + code_len, str_pool, str_len);

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(rom); cf_die(0, "cannot open '%s'", out_path); }
    fwrite(rom, 1, 16384u, f);
    fclose(f);
    free(rom);
}

static void write_gb_rom(const char *out_path, const uint8_t *code, uint32_t code_len,
                         uint32_t entry_off, uint32_t init_off, bool has_init,
                         const uint8_t *str_pool, uint32_t str_len) {
    static const uint8_t nintendo_logo[48] = {
        0xCE,0xED,0x66,0x66,0xCC,0x0D,0x00,0x0B,0x03,0x73,0x00,0x83,0x00,0x0C,0x00,0x0D,
        0x00,0x08,0x11,0x1F,0x88,0x89,0x00,0x0E,0xDC,0xCC,0x6E,0xE6,0xDD,0xDD,0xD9,0x99,
        0xBB,0xBB,0x67,0x63,0x6E,0x0E,0xEC,0xCC,0xDD,0xDC,0x99,0x9F,0xBB,0xB9,0x33,0x3E
    };
    const uint32_t rom_size = 32768u;
    uint8_t *rom = (uint8_t *)calloc(1u, rom_size);
    if (!rom) cf_die(0, "Z80/GB: out of memory");

    /* $0100: NOP; JP 0x0150 */
    Z80Buf b0 = { rom + 0x0100u, 0, 4u };
    z80_nop(&b0);
    z80_jp(&b0, 0x0150u);

    memcpy(rom + 0x0104u, nintendo_logo, sizeof(nintendo_logo));
    memcpy(rom + 0x0134u, "CFABRIC MANDEL", 14u);
    rom[0x0147u] = 0x00u; /* ROM ONLY */
    rom[0x0148u] = 0x00u; /* 32 KB */

    /* $0150: 13-byte startup stub -> code starts at $015D */
    Z80Buf b = { rom + 0x0150u, 0, 16u };
    const uint16_t code_base = 0x015Du;
    z80_di(&b);
    z80_ld_rr_nn(&b, Z80_RP_SP, 0xDFFFu);
    if (has_init) {
        z80_call(&b, (uint16_t)(code_base + init_off));
    } else {
        z80_nop(&b); z80_nop(&b); z80_nop(&b);
    }
    z80_call(&b, (uint16_t)(code_base + entry_off));
    z80_halt(&b);
    z80_jr(&b, -3);

    if (code_len > 0 && code_base + code_len <= rom_size)
        memcpy(rom + code_base, code, code_len);
    if (str_len > 0 && code_base + code_len + str_len <= rom_size)
        memcpy(rom + code_base + code_len, str_pool, str_len);

    /* Header checksum ($0134..$014C) at $014D */
    uint8_t hsum = 0;
    for (uint32_t i = 0x0134u; i <= 0x014Cu; i++) hsum = (uint8_t)(hsum - rom[i] - 1u);
    rom[0x014Du] = hsum;

    /* Global checksum at $014E..$014F */
    uint16_t gsum = 0;
    for (uint32_t i = 0; i < rom_size; i++) {
        if (i != 0x014Eu && i != 0x014Fu) gsum = (uint16_t)(gsum + rom[i]);
    }
    rom[0x014Eu] = (uint8_t)((gsum >> 8) & 0xFFu);
    rom[0x014Fu] = (uint8_t)(gsum & 0xFFu);

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(rom); cf_die(0, "cannot open '%s'", out_path); }
    fwrite(rom, 1, rom_size, f);
    fclose(f);
    free(rom);
}

void cf_bm_z80_write_com(const char *out_path, const uint8_t *code, uint32_t code_len,
                         uint32_t entry_off, uint32_t init_off, bool has_init,
                         const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    (void)data_used;
    if (ends_with(out_path, ".gb")) {
        write_gb_rom(out_path, code, code_len, entry_off, init_off, has_init, str_pool, str_len);
        return;
    }
    if (ends_with(out_path, ".sna")) {
        write_sna(out_path, code, code_len, entry_off, str_pool, str_len);
        return;
    }
    if (ends_with(out_path, ".rom")) {
        write_msx_rom(out_path, code, code_len, entry_off, str_pool, str_len);
        return;
    }

    /* CP/M supplies the return address. The emitter places main first,
     * so execution falls into it after the optional initializer call. */
    uint8_t stub[3];
    Z80Buf b = { stub, 0, sizeof(stub) };
    if (entry_off != 0) cf_die(0, "CP/M: entry must be first");
    if (CPM_ORG + cf_cpm_startup_size() + code_len + str_len > 0x10000u)
        cf_die(0, "CP/M: image exceeds the 16-bit address space");
    if (has_init) z80_call(&b, (uint16_t)(CPM_ORG + sizeof(stub) + init_off));

    FILE *f = fopen(out_path, "wb");
    if (!f) cf_die(0, "cannot open Z80 output '%s'", out_path);

    if (fwrite(stub, 1, b.off, f) != b.off ||
        (code_len > 0 && fwrite(code, 1, code_len, f) != code_len) ||
        (str_len > 0 && fwrite(str_pool, 1, str_len, f) != str_len)) {
        fclose(f);
        cf_die(0, "failed writing Z80 output '%s'", out_path);
    }
    fclose(f);
}
