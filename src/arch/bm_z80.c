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

    if (0x4000u + (uint64_t)code_len + str_len > 0xbf00u)
        cf_die(0, "Z80: program too large for ZX snapshot");
    uint8_t *ram = (uint8_t *)calloc(1, 49152u);
    if (!ram) cf_die(0, "out of memory for .SNA");

    /* Copy code at 0x8000 (offset 0x4000 in 48K RAM) */
    if (code_len)
        memcpy(ram + 0x4000u, code, code_len);
    if (str_len)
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
    if (0x12u + (uint64_t)code_len + str_len > 16384u)
        cf_die(0, "Z80: program too large for MSX ROM");
    uint8_t *rom = (uint8_t *)calloc(1, 16384u);
    if (!rom) cf_die(0, "out of memory for .ROM");

    /* MSX ROM header: "AB", INIT=0x400A, stub at 0x400A sets SP=0xF380, CALLs main, HALT */
    rom[0] = 'A'; rom[1] = 'B';
    rom[2] = 0x0au; rom[3] = 0x40u; /* INIT = 0x400A */

    Z80Buf b = { rom + 0x0au, 0, 8 };
    z80_di(&b);
    z80_ld_rr_nn(&b, Z80_RP_SP, 0xf380u);
    z80_call(&b, (uint16_t)(0x4012u + entry_off));
    z80_halt(&b);

    if (code_len)
        memcpy(rom + 0x12u, code, code_len);
    if (str_len)
        memcpy(rom + 0x12u + code_len, str_pool, str_len);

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

/* ---------------------------------------------------------------------------
 * Amstrad CPC 464/664
 *
 * CPC binaries load at &4000 and leave the 16 KB screen at &C000 alone.  A
 * 16-byte startup stub at &4000 sets up a stack and calls the initializer (if
 * any) and main(); the compiled code follows at &4010.
 * ------------------------------------------------------------------------- */

#define CPC_STUB_ADDR   0x4000u
#define CPC_CODE_ADDR   0x4010u
#define CPC_STACK_TOP   0xBFF0u
#define CPC_STUB_SIZE   16u

/* Gate Array hardware colour numbers (5-bit) for a few CPC palette entries. */
#define CPC_COL_BLACK   20u
#define CPC_COL_WHITE   11u
#define CPC_COL_RED     12u
#define CPC_COL_YELLOW  10u

/* Mode 1, upper ROM disabled, lower ROM enabled: Gate Array command 0x89. */
#define CPC_MODE1_NOROM 0x89u

static void cpc_build_stub(uint8_t *buf, uint32_t entry_off, uint32_t init_off, bool has_init) {
    Z80Buf b = { buf, 0, CPC_STUB_SIZE };
    z80_di(&b);
    z80_ld_rr_nn(&b, Z80_RP_SP, CPC_STACK_TOP);
    if (has_init) z80_call(&b, (uint16_t)(CPC_CODE_ADDR + init_off));
    z80_call(&b, (uint16_t)(CPC_CODE_ADDR + entry_off));
    z80_halt(&b);
    while (b.off < CPC_STUB_SIZE) z80_nop(&b);
}

static void cpc_fill_image(uint8_t *ram, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len) {
    if ((uint32_t)CPC_CODE_ADDR + code_len + str_len > 0x10000u)
        cf_die(0, "CPC: image exceeds the 64 KB address space");
    cpc_build_stub(ram + CPC_STUB_ADDR, entry_off, init_off, has_init);
    if (code_len > 0) memcpy(ram + CPC_CODE_ADDR, code, code_len);
    if (str_len > 0) memcpy(ram + CPC_CODE_ADDR + code_len, str_pool, str_len);
}

static void write_cpc_sna(const char *out_path, const uint8_t *code, uint32_t code_len,
                          uint32_t entry_off, uint32_t init_off, bool has_init,
                          const uint8_t *str_pool, uint32_t str_len) {
    /* CPCEMU .SNA (as loaded by MAME's Amstrad driver):
     * 0x000 id "MV - SNA", 0x011 AF, ... 0x024 PC, 0x02E pen,
     * 0x02F-0x03F inks, 0x040 Gate Array mode/config, 0x043 CRTC R0..R17,
     * 0x055 upper ROM, 0x056-0x059 PPI, 0x05A-0x06A PSG, 0x06B memory KiB,
     * 0x100 64 KB RAM. */
    static const uint8_t crtc_40x25[18] = {
        63, 40, 46, 0x8E, 38, 0, 25, 30, 0, 7, 0, 0, 0x30, 0, 0, 0, 0, 0
    };
    uint8_t *ram = (uint8_t *)calloc(1, 0x10000u);
    uint8_t hdr[256];
    if (!ram) cf_die(0, "out of memory for CPC .SNA");

    cpc_fill_image(ram, code, code_len, entry_off, init_off, has_init, str_pool, str_len);

    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "MV - SNA", 8);
    hdr[0x08] = 1;                          /* snapshot version */
    hdr[0x21] = (uint8_t)(CPC_STACK_TOP & 0xffu);
    hdr[0x22] = (uint8_t)(CPC_STACK_TOP >> 8);
    hdr[0x23] = (uint8_t)(CPC_STUB_ADDR & 0xffu);
    hdr[0x24] = (uint8_t)(CPC_STUB_ADDR >> 8);
    hdr[0x25] = 1;                          /* IM 1 */
    hdr[0x2E] = 0;                          /* selected pen */
    hdr[0x2F + 0] = CPC_COL_BLACK;
    hdr[0x2F + 1] = CPC_COL_WHITE;
    hdr[0x2F + 2] = CPC_COL_RED;
    hdr[0x2F + 3] = CPC_COL_YELLOW;
    hdr[0x2F + 16] = CPC_COL_BLACK;         /* border */
    hdr[0x40] = CPC_MODE1_NOROM;            /* mode 1, upper ROM off */
    hdr[0x41] = 0x00;                       /* default RAM configuration */
    memcpy(hdr + 0x43, crtc_40x25, sizeof(crtc_40x25));
    hdr[0x55] = 0;                         /* upper ROM bank */
    hdr[0x56] = 0x00;                       /* PPI port A */
    hdr[0x57] = 0x00;                       /* PPI port B */
    hdr[0x58] = 0x00;                       /* PPI port C */
    hdr[0x59] = 0x82;                       /* PPI control: all ports output */
    hdr[0x6B] = 64;                        /* 64 KB RAM */
    hdr[0x6C] = 0;

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(ram); cf_die(0, "cannot open '%s'", out_path); }
    if (fwrite(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        fwrite(ram, 1, 0x10000u, f) != 0x10000u) {
        fclose(f); free(ram);
        cf_die(0, "failed writing CPC snapshot '%s'", out_path);
    }
    fclose(f);
    free(ram);
}

#define CPC_TRACKS       40u
#define CPC_SIDES        1u
#define CPC_SECTORS      9u
#define CPC_SECTOR_SIZE  512u
#define CPC_TRACK_SIZE   (256u + CPC_SECTORS * CPC_SECTOR_SIZE)
#define CPC_DISK_SIZE    (CPC_TRACKS * CPC_SECTORS * CPC_SECTOR_SIZE)
#define CPC_DIR_OFFSET   0u
#define CPC_DIR_BLOCKS   2u
#define CPC_BLOCK_SIZE   1024u

static void cpc_write_amsdos_header(uint8_t *h, const char *name11, uint16_t load,
                                   uint16_t entry, uint32_t data_len) {
    memset(h, 0, 128);
    h[0] = 0;                              /* user */
    memcpy(h + 1, name11, 11);
    h[0x12] = 2;                           /* binary */
    h[0x15] = (uint8_t)(load & 0xffu);
    h[0x16] = (uint8_t)(load >> 8);
    h[0x18] = (uint8_t)(data_len & 0xffu);
    h[0x19] = (uint8_t)((data_len >> 8) & 0xffu);
    h[0x1A] = (uint8_t)(entry & 0xffu);
    h[0x1B] = (uint8_t)(entry >> 8);
    h[0x40] = (uint8_t)(data_len & 0xffu);
    h[0x41] = (uint8_t)((data_len >> 8) & 0xffu);
    h[0x42] = (uint8_t)((data_len >> 16) & 0xffu);
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 0x43u; i++) sum += h[i];
    h[0x43] = (uint8_t)(sum & 0xffu);
    h[0x44] = (uint8_t)((sum >> 8) & 0xffu);
}

static void write_cpc_dsk(const char *out_path, const uint8_t *code, uint32_t code_len,
                          uint32_t entry_off, uint32_t init_off, bool has_init,
                          const uint8_t *str_pool, uint32_t str_len) {
    static const char fname[11] = { 'M','A','N','D','E','L',' ',' ','B','I','N' };
    if ((uint64_t)CPC_CODE_ADDR + code_len + str_len > 0x10000u)
        cf_die(0, "CPC .DSK: binary exceeds address space");
    uint32_t payload_len = CPC_STUB_SIZE + code_len + str_len;
    uint32_t file_len = 128u + payload_len;
    uint8_t *disk = (uint8_t *)malloc(CPC_DISK_SIZE);
    uint8_t *img = (uint8_t *)malloc(file_len);
    if (!disk || !img) { free(disk); free(img); cf_die(0, "out of memory for CPC .DSK"); }

    memset(disk, 0xE5, CPC_DISK_SIZE);

    /* AMSDOS file: 128-byte header, then the stub + code + strings. */
    cpc_write_amsdos_header(img, fname, CPC_STUB_ADDR, CPC_STUB_ADDR, payload_len);
    cpc_build_stub(img + 128, entry_off, init_off, has_init);
    if (code_len) memcpy(img + 128 + CPC_STUB_SIZE, code, code_len);
    if (str_len) memcpy(img + 128 + CPC_STUB_SIZE + code_len, str_pool, str_len);

    if (file_len > CPC_DISK_SIZE - CPC_DIR_BLOCKS * CPC_BLOCK_SIZE)
        cf_die(0, "CPC .DSK: binary is too large for a 180 KB disk");
    if ((file_len + 128u * 128u - 1u) / (128u * 128u) > 64u)
        cf_die(0, "CPC .DSK: binary needs more than 64 directory extents");
    memcpy(disk + CPC_DIR_BLOCKS * CPC_BLOCK_SIZE, img, file_len);

    /* CP/M directory entries: one per 16 KB extent. */
    uint32_t remaining = file_len;
    uint32_t block = CPC_DIR_BLOCKS;
    uint32_t dirent = CPC_DIR_OFFSET;
    uint32_t extent = 0;
    while (remaining > 0) {
        uint32_t chunk = remaining > 128u * 128u ? 128u * 128u : remaining;
        uint8_t *de = disk + dirent;
        memset(de, 0, 32);
        de[0] = 0;
        memcpy(de + 1, fname, 11);
        de[12] = (uint8_t)extent;
        de[15] = (uint8_t)((chunk + 127u) / 128u);
        uint32_t blocks = (chunk + CPC_BLOCK_SIZE - 1u) / CPC_BLOCK_SIZE;
        for (uint32_t j = 0; j < blocks; j++) de[16 + j] = (uint8_t)block++;
        dirent += 32;
        remaining -= chunk;
        extent++;
    }

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(disk); free(img); cf_die(0, "cannot open '%s'", out_path); }

    uint8_t hdr[256];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "MV - CPCEMU Disk-File\r\nDisk-Info\r\n", 34);
    memcpy(hdr + 0x22, "CFabric", 7);
    hdr[0x30] = (uint8_t)CPC_TRACKS;
    hdr[0x31] = (uint8_t)CPC_SIDES;
    hdr[0x32] = (uint8_t)(CPC_TRACK_SIZE & 0xffu);
    hdr[0x33] = (uint8_t)(CPC_TRACK_SIZE >> 8);
    fwrite(hdr, 1, sizeof(hdr), f);

    for (uint32_t t = 0; t < CPC_TRACKS; t++) {
        memset(hdr, 0, sizeof(hdr));
        memcpy(hdr, "Track-Info\r\n", 12);
        hdr[0x10] = (uint8_t)t;
        hdr[0x11] = 0;
        hdr[0x14] = 2;                     /* 512-byte sectors */
        hdr[0x15] = CPC_SECTORS;
        hdr[0x16] = 0x4E;                   /* gap 3 */
        hdr[0x17] = 0xE5;                   /* filler */
        for (uint32_t s = 0; s < CPC_SECTORS; s++) {
            uint8_t *sd = hdr + 0x18 + s * 8u;
            sd[0] = (uint8_t)t;
            sd[1] = 0;
            sd[2] = (uint8_t)(0xC1u + s);
            sd[3] = 2;
            sd[4] = 0;
            sd[5] = 0;
            sd[6] = 0;
            sd[7] = 2;                     /* 0x0200 = 512 bytes */
        }
        fwrite(hdr, 1, sizeof(hdr), f);
        fwrite(disk + t * CPC_SECTORS * CPC_SECTOR_SIZE, 1, CPC_SECTORS * CPC_SECTOR_SIZE, f);
    }

    fclose(f);
    free(disk);
    free(img);
}

/* Build the flat CP/M/ MSX-DOS .COM image: optional initializer call, code,
 * string pool.  Both the CP/M writer and the MSX-DOS disk writer use it. */
static uint8_t *build_com_image(const uint8_t *code, uint32_t code_len,
                                uint32_t entry_off, uint32_t init_off, bool has_init,
                                const uint8_t *str_pool, uint32_t str_len,
                                uint32_t *out_len) {
    uint8_t stub[3];
    Z80Buf b = { stub, 0, sizeof(stub) };
    if (entry_off != 0) cf_die(0, "CP/M: entry must be first");
    if (CPM_ORG + cf_cpm_startup_size() + code_len + str_len > 0x10000u)
        cf_die(0, "CP/M: image exceeds the 16-bit address space");
    if (has_init) z80_call(&b, (uint16_t)(CPM_ORG + sizeof(stub) + init_off));

    uint32_t len = b.off + code_len + str_len;
    uint8_t *img = (uint8_t *)malloc(len ? len : 1u);
    if (!img) cf_die(0, "out of memory for .COM image");
    memcpy(img, stub, b.off);
    if (code_len) memcpy(img + b.off, code, code_len);
    if (str_len) memcpy(img + b.off + code_len, str_pool, str_len);
    *out_len = len;
    return img;
}

/* --- MSX-DOS FAT12 disk image ------------------------------------------- */

#define MSX_SECTOR_SIZE   512u
#define MSX_SECTORS       9u
#define MSX_HEADS         2u
#define MSX_TRACKS        80u
#define MSX_IMAGE_SIZE    (MSX_TRACKS * MSX_HEADS * MSX_SECTORS * MSX_SECTOR_SIZE)
#define MSX_SPC           2u                     /* sectors per cluster */
#define MSX_RESERVED      1u
#define MSX_NFATS         2u
#define MSX_ROOT_ENTRIES  112u
#define MSX_FAT_SECTORS   9u
#define MSX_ROOT_SECTORS  ((MSX_ROOT_ENTRIES * 32u + MSX_SECTOR_SIZE - 1u) / MSX_SECTOR_SIZE)
#define MSX_DATA_SECTOR   (MSX_RESERVED + MSX_NFATS * MSX_FAT_SECTORS + MSX_ROOT_SECTORS)
#define MSX_TOTAL_SECTORS ((MSX_IMAGE_SIZE) / MSX_SECTOR_SIZE)

static void put16le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void fat12_set(uint8_t *fat, uint32_t cluster, uint16_t value) {
    uint32_t off = cluster + cluster / 2u;
    if (cluster & 1u) {
        fat[off] = (uint8_t)((fat[off] & 0x0Fu) | ((value & 0x0Fu) << 4));
        fat[off + 1] = (uint8_t)(value >> 4);
    } else {
        fat[off] = (uint8_t)(value & 0xFFu);
        fat[off + 1] = (uint8_t)((fat[off + 1] & 0xF0u) | ((value >> 8) & 0x0Fu));
    }
}

static void write_msx_dsk(const char *out_path, const uint8_t *code, uint32_t code_len,
                          uint32_t entry_off, uint32_t init_off, bool has_init,
                          const uint8_t *str_pool, uint32_t str_len) {
    uint32_t com_len = 0;
    uint8_t *com = build_com_image(code, code_len, entry_off, init_off, has_init,
                                   str_pool, str_len, &com_len);
    uint8_t *img = (uint8_t *)calloc(1, MSX_IMAGE_SIZE);
    if (!img) { free(com); cf_die(0, "out of memory for MSX .DSK"); }

    uint32_t clusters = (com_len + MSX_SPC * MSX_SECTOR_SIZE - 1u) / (MSX_SPC * MSX_SECTOR_SIZE);
    uint32_t max_clusters = (MSX_TOTAL_SECTORS - MSX_DATA_SECTOR) / MSX_SPC;
    if (clusters > max_clusters) { free(com); free(img); cf_die(0, "MSX .DSK: binary is too large"); }

    /* Boot sector / BPB. */
    img[0x00] = 0xEB; img[0x01] = 0x3C; img[0x02] = 0x90;
    memcpy(img + 0x03, "MSX-DOS ", 8);
    put16le(img + 0x0B, MSX_SECTOR_SIZE);
    img[0x0D] = MSX_SPC;
    put16le(img + 0x0E, MSX_RESERVED);
    img[0x10] = MSX_NFATS;
    put16le(img + 0x11, MSX_ROOT_ENTRIES);
    put16le(img + 0x13, (uint16_t)MSX_TOTAL_SECTORS);
    img[0x15] = 0xF9;
    put16le(img + 0x16, MSX_FAT_SECTORS);
    put16le(img + 0x18, MSX_SECTORS);
    put16le(img + 0x1A, MSX_HEADS);
    img[0x24] = 0;                          /* drive number */
    img[0x26] = 0x29;                       /* extended boot signature */
    put32le(img + 0x27, 0x43464252u);       /* volume serial */
    memcpy(img + 0x2B, "CFABRIC    ", 11);
    memcpy(img + 0x36, "FAT12   ", 8);
    img[0x3E] = 0xC9;                       /* RET: not a bootable system disk */
    img[0x1FE] = 0x55; img[0x1FF] = 0xAA;

    /* Two FAT copies. */
    uint8_t *fat = img + MSX_RESERVED * MSX_SECTOR_SIZE;
    fat[0] = 0xF9; fat[1] = 0xFF; fat[2] = 0xFF;
    for (uint32_t c = 0; c < clusters; c++) {
        uint16_t next = (c + 1u == clusters) ? 0xFFFu : (uint16_t)(2u + c + 1u);
        fat12_set(fat, 2u + c, next);
    }
    memcpy(fat + MSX_FAT_SECTORS * MSX_SECTOR_SIZE, fat, MSX_FAT_SECTORS * MSX_SECTOR_SIZE);

    /* Root directory entry. */
    uint8_t *de = img + (MSX_RESERVED + MSX_NFATS * MSX_FAT_SECTORS) * MSX_SECTOR_SIZE;
    memcpy(de, "MANDEL  COM", 11);
    de[11] = 0x20;                         /* archive */
    put16le(de + 26, 2);                    /* first cluster */
    put32le(de + 28, com_len);

    memcpy(img + MSX_DATA_SECTOR * MSX_SECTOR_SIZE, com, com_len);

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(com); free(img); cf_die(0, "cannot open '%s'", out_path); }
    if (fwrite(img, 1, MSX_IMAGE_SIZE, f) != MSX_IMAGE_SIZE) {
        fclose(f); free(com); free(img);
        cf_die(0, "failed writing MSX disk '%s'", out_path);
    }
    fclose(f);
    free(com);
    free(img);
}

void cf_bm_z80_write_com(const char *out_path, const uint8_t *code, uint32_t code_len,
                         uint32_t entry_off, uint32_t init_off, bool has_init,
                         const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    (void)data_used;
    if (ends_with(out_path, ".dsk")) {
        if (g_cf.z80_machine == CF_Z80_MACHINE_MSX2)
            write_msx_dsk(out_path, code, code_len, entry_off, init_off, has_init, str_pool, str_len);
        else
            write_cpc_dsk(out_path, code, code_len, entry_off, init_off, has_init, str_pool, str_len);
        return;
    }
    if (ends_with(out_path, ".gb")) {
        write_gb_rom(out_path, code, code_len, entry_off, init_off, has_init, str_pool, str_len);
        return;
    }
    if (ends_with(out_path, ".sna")) {
        if (g_cf.z80_machine == CF_Z80_MACHINE_CPC)
            write_cpc_sna(out_path, code, code_len, entry_off, init_off, has_init, str_pool, str_len);
        else
            write_sna(out_path, code, code_len, entry_off, str_pool, str_len);
        return;
    }
    if (ends_with(out_path, ".rom")) {
        write_msx_rom(out_path, code, code_len, entry_off, str_pool, str_len);
        return;
    }

    /* CP/M supplies the return address. The emitter places main first,
     * so execution falls into it after the optional initializer call. */
    uint32_t com_len = 0;
    uint8_t *com = build_com_image(code, code_len, entry_off, init_off, has_init,
                                   str_pool, str_len, &com_len);
    FILE *f = fopen(out_path, "wb");
    if (!f) { free(com); cf_die(0, "cannot open Z80 output '%s'", out_path); }

    if (fwrite(com, 1, com_len, f) != com_len) {
        fclose(f); free(com);
        cf_die(0, "failed writing Z80 output '%s'", out_path);
    }
    fclose(f);
    free(com);
}
