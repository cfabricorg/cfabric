/* ============================================================================
 * CFabric — MOS 6502 binary emitter: Raw .bin, C64 .prg, Apple II .a2,
 * Apple I .a1/.mon, BBC .ssd, Atari 800 .xex
 * ============================================================================ */
#include "cfabric_ir.h"
#include "m6502_enc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZP_SP 0x0Au
/* Atari 800: the OS owns zero page $00-$7F, so the register file (and the
 * software stack pointer at offset 8) lives at $80-$8D. */
#define ATARI_ZP_SP      0x88u
#define ATARI_STUB_SIZE  32u
/* NES: PRG starts at $8000, so a 32-byte stub at $8000 puts code at $8020. */
#define NES_STUB_SIZE    32u
#define NES_PRG_SIZE     32768u

static bool ends_with(const char *s, const char *suf) {
    size_t sl = strlen(s), xl = strlen(suf);
    return sl >= xl && strcmp(s + sl - xl, suf) == 0;
}

/* BBC Micro startup: set Mode 5 through the MOS, install a four-colour
 * palette, disable interrupts, then run the program and stay there.  The
 * stub is padded to a fixed size so the code base is predictable. */
#define BBC_STUB_SIZE 160u
#define BBC_OSWRCH    0xFFEEu
#define BBC_ULA_PAL   0xFE21u

static void bbc_vdu(M6502Buf *b, uint8_t v) {
    m6502_lda_imm(b, v);
    m6502_jsr(b, BBC_OSWRCH);
}

static uint32_t emit_startup_stub(uint8_t *stub, uint16_t stack_top, uint16_t code_base,
                                  uint32_t entry_off, uint32_t init_off, bool has_init,
                                  bool use_brk, bool is_bbc) {
    if (is_bbc) {
        M6502Buf b = { stub, 0, BBC_STUB_SIZE };
        uint16_t stub_addr = (uint16_t)(code_base - BBC_STUB_SIZE);
        m6502_cld(&b);

        /* VDU 22,5: Mode 5 (160x256, 4 colours). */
        bbc_vdu(&b, 22);
        bbc_vdu(&b, 5);
        /* VDU 19,L,P,0,0,0 for logical 0..3 -> black, red, blue, white. */
        static const uint8_t pal[4][2] = { {0,0}, {1,1}, {2,4}, {3,7} };
        for (uint32_t i = 0; i < 4; i++) {
            bbc_vdu(&b, 19);
            bbc_vdu(&b, pal[i][0]);
            bbc_vdu(&b, pal[i][1]);
            bbc_vdu(&b, 0);
            bbc_vdu(&b, 0);
            bbc_vdu(&b, 0);
        }

        m6502_sei(&b);
        m6502_lda_imm(&b, (uint8_t)(stack_top & 0xffu));
        m6502_sta_zp(&b, ZP_SP);
        m6502_lda_imm(&b, (uint8_t)(stack_top >> 8));
        m6502_sta_zp(&b, ZP_SP + 1u);
        if (has_init) {
            m6502_jsr(&b, (uint16_t)(code_base + init_off));
        } else {
            m6502_nop(&b); m6502_nop(&b); m6502_nop(&b);
        }
        m6502_jsr(&b, (uint16_t)(code_base + entry_off));
        uint32_t jmp_off = b.off;
        m6502_jmp(&b, 0);
        uint16_t self = (uint16_t)(stub_addr + jmp_off);
        stub[jmp_off + 1u] = (uint8_t)(self & 0xffu);
        stub[jmp_off + 2u] = (uint8_t)(self >> 8);
        while (b.off < BBC_STUB_SIZE) m6502_nop(&b);
        return BBC_STUB_SIZE;
    }

    M6502Buf b = { stub, 0, 16u };
    m6502_cld(&b);
    m6502_lda_imm(&b, (uint8_t)(stack_top & 0xffu));
    m6502_sta_zp(&b, ZP_SP);
    m6502_lda_imm(&b, (uint8_t)(stack_top >> 8));
    m6502_sta_zp(&b, ZP_SP + 1u);
    if (has_init) {
        m6502_jsr(&b, (uint16_t)(code_base + init_off));
    } else {
        m6502_nop(&b); m6502_nop(&b); m6502_nop(&b);
    }
    m6502_jsr(&b, (uint16_t)(code_base + entry_off));
    if (use_brk) m6502_brk(&b);
    else m6502_rts(&b);
    return 16u;
}

/* Atari 800 startup: set the software stack pointer, run init/main, then spin
 * so the graphics screen stays visible.  32 bytes so a JSR init fits. */
static uint32_t emit_atari_stub(uint8_t *stub, uint16_t stack_top, uint16_t code_base,
                               uint32_t entry_off, uint32_t init_off, bool has_init) {
    M6502Buf b = { stub, 0, ATARI_STUB_SIZE };
    uint16_t stub_addr = (uint16_t)(code_base - ATARI_STUB_SIZE);
    m6502_cld(&b);
    m6502_lda_imm(&b, (uint8_t)(stack_top & 0xffu));
    m6502_sta_zp(&b, ATARI_ZP_SP);
    m6502_lda_imm(&b, (uint8_t)(stack_top >> 8));
    m6502_sta_zp(&b, ATARI_ZP_SP + 1u);
    if (has_init) {
        m6502_jsr(&b, (uint16_t)(code_base + init_off));
    } else {
        m6502_nop(&b); m6502_nop(&b); m6502_nop(&b);
    }
    m6502_jsr(&b, (uint16_t)(code_base + entry_off));
    uint32_t jmp_off = b.off;
    m6502_jmp(&b, 0);
    uint16_t self = (uint16_t)(stub_addr + jmp_off);
    stub[jmp_off + 1u] = (uint8_t)(self & 0xffu);
    stub[jmp_off + 2u] = (uint8_t)(self >> 8);
    while (b.off < ATARI_STUB_SIZE) m6502_nop(&b);
    return ATARI_STUB_SIZE;
}

/* Atari DOS 2.0S executable (.xex): a $FF $FF header, one load segment for the
 * program, then a $02E0 segment that sets the run address. */
static void write_atari_xex(const char *out_path, const uint8_t *stub, uint32_t stub_len,
                            const uint8_t *code, uint32_t code_len,
                            const uint8_t *str_pool, uint32_t str_len,
                            uint16_t code_base) {
    uint32_t total = stub_len + code_len + str_len;
    uint16_t start = (uint16_t)(code_base - stub_len);
    uint16_t end = (uint16_t)(start + total - 1u);

    FILE *f = fopen(out_path, "wb");
    if (!f) cf_die(0, "cannot open '%s'", out_path);
    uint8_t hdr[6] = { 0xFF, 0xFF,
                       (uint8_t)(start & 0xffu), (uint8_t)(start >> 8),
                       (uint8_t)(end & 0xffu), (uint8_t)(end >> 8) };
    uint8_t run[6] = { 0xE0, 0x02, 0xE1, 0x02,
                      (uint8_t)(start & 0xffu), (uint8_t)(start >> 8) };
    if (fwrite(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        (stub_len && fwrite(stub, 1, stub_len, f) != stub_len) ||
        (code_len && fwrite(code, 1, code_len, f) != code_len) ||
        (str_len && fwrite(str_pool, 1, str_len, f) != str_len) ||
        fwrite(run, 1, sizeof(run), f) != sizeof(run)) {
        fclose(f);
        cf_die(0, "failed writing Atari executable '%s'", out_path);
    }
    fclose(f);
}

/* NES startup: interrupts off, hardware stack at $01FF, software stack pointer
 * set, init/main, then spin.  The NMI/IRQ vectors point at the trailing RTI so
 * a stray interrupt returns instead of re-running the program. */
static uint32_t emit_nes_stub(uint8_t *stub, uint16_t stack_top, uint16_t code_base,
                             uint32_t entry_off, uint32_t init_off, bool has_init,
                             uint32_t *rti_off) {
    M6502Buf b = { stub, 0, NES_STUB_SIZE };
    uint16_t stub_addr = (uint16_t)(code_base - NES_STUB_SIZE);
    m6502_sei(&b);
    m6502_cld(&b);
    m6502_ldx_imm(&b, 0xFFu);
    m6502_emit8(&b, 0x9Au); /* TXS */
    m6502_lda_imm(&b, (uint8_t)(stack_top & 0xffu));
    m6502_sta_zp(&b, ZP_SP);
    m6502_lda_imm(&b, (uint8_t)(stack_top >> 8));
    m6502_sta_zp(&b, ZP_SP + 1u);
    if (has_init) {
        m6502_jsr(&b, (uint16_t)(code_base + init_off));
    } else {
        m6502_nop(&b); m6502_nop(&b); m6502_nop(&b);
    }
    m6502_jsr(&b, (uint16_t)(code_base + entry_off));
    uint32_t jmp_off = b.off;
    m6502_jmp(&b, 0);
    uint16_t self = (uint16_t)(stub_addr + jmp_off);
    stub[jmp_off + 1u] = (uint8_t)(self & 0xffu);
    stub[jmp_off + 2u] = (uint8_t)(self >> 8);
    *rti_off = b.off;
    m6502_emit8(&b, 0x40u); /* RTI */
    while (b.off < NES_STUB_SIZE) m6502_nop(&b);
    return NES_STUB_SIZE;
}

/* NES iNES cartridge: header, 32K PRG at $8000 (stub, code, strings, vectors)
 * and CHR-RAM (the program uploads pattern data at runtime). */
static void write_nes_rom(const char *out_path, const uint8_t *stub, uint32_t stub_len,
                          const uint8_t *code, uint32_t code_len,
                          const uint8_t *str_pool, uint32_t str_len,
                          uint32_t rti_off) {
    uint8_t *prg = (uint8_t *)malloc(NES_PRG_SIZE);
    if (!prg) cf_die(0, "out of memory for NES PRG");
    memset(prg, 0xFF, NES_PRG_SIZE);
    uint32_t total = stub_len + code_len + str_len;
    if (total > NES_PRG_SIZE - 16u) { free(prg); cf_die(0, "NES: program is too large"); }
    memcpy(prg, stub, stub_len);
    if (code_len) memcpy(prg + stub_len, code, code_len);
    if (str_len) memcpy(prg + stub_len + code_len, str_pool, str_len);

    /* Vectors at $FFFA: NMI, RESET, IRQ (little-endian). */
    uint16_t rti = (uint16_t)(0x8000u + rti_off);
    uint16_t reset = 0x8000u;
    prg[0x7FFA] = (uint8_t)(rti & 0xffu);   prg[0x7FFB] = (uint8_t)(rti >> 8);
    prg[0x7FFC] = (uint8_t)(reset & 0xffu); prg[0x7FFD] = (uint8_t)(reset >> 8);
    prg[0x7FFE] = (uint8_t)(rti & 0xffu);   prg[0x7FFF] = (uint8_t)(rti >> 8);

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(prg); cf_die(0, "cannot open '%s'", out_path); }
    static const uint8_t ines_hdr[16] = {
        'N', 'E', 'S', 0x1A,
        2,                    /* 2 x 16K PRG banks */
        0,                    /* CHR-RAM (no CHR-ROM banks) */
        0x00,                 /* mapper 0, horizontal mirroring */
        0x00, 0, 0, 0, 0, 0, 0, 0
    };
    bool ok = fwrite(ines_hdr, 1, sizeof(ines_hdr), f) == sizeof(ines_hdr) &&
              fwrite(prg, 1, NES_PRG_SIZE, f) == NES_PRG_SIZE;
    fclose(f);
    free(prg);
    if (!ok) cf_die(0, "failed writing NES ROM '%s'", out_path);
}

#define DFS_SECTOR_SIZE       256u
#define DFS_TRACKS            80u
#define DFS_SECTORS_PER_TRACK 10u
#define DFS_TOTAL_SECTORS     (DFS_TRACKS * DFS_SECTORS_PER_TRACK)
#define DFS_IMAGE_SIZE        (DFS_TOTAL_SECTORS * DFS_SECTOR_SIZE)

static void dfs_entry(uint8_t *cat, uint32_t idx, const char *name,
                      uint32_t load, uint32_t exec, uint32_t len, uint32_t start) {
    uint8_t *e1 = cat + 8u + idx * 8u;
    uint8_t *e2 = cat + 0x100u + 8u + idx * 8u;
    memset(e1, ' ', 7);
    uint32_t n = (uint32_t)strlen(name);
    if (n > 7u) n = 7u;
    memcpy(e1, name, n);
    e1[7] = '$';
    e2[0] = (uint8_t)(load & 0xffu);
    e2[1] = (uint8_t)((load >> 8) & 0xffu);
    e2[2] = (uint8_t)(exec & 0xffu);
    e2[3] = (uint8_t)((exec >> 8) & 0xffu);
    e2[4] = (uint8_t)(len & 0xffu);
    e2[5] = (uint8_t)((len >> 8) & 0xffu);
    e2[6] = (uint8_t)(((start >> 8) & 3u) |
                     (((load >> 16) & 3u) << 2) |
                     (((len >> 16) & 3u) << 4) |
                     (((exec >> 16) & 3u) << 6));
    e2[7] = (uint8_t)(start & 0xffu);
}

static void write_bbc_ssd(const char *out_path, const uint8_t *stub, uint32_t stub_len,
                          const uint8_t *code, uint32_t code_len,
                          const uint8_t *str_pool, uint32_t str_len, uint16_t entry) {
    uint8_t *img = (uint8_t *)calloc(1, DFS_IMAGE_SIZE);
    if (!img) cf_die(0, "out of memory for BBC .ssd");

    uint32_t bin_len = stub_len + code_len + str_len;
    uint32_t bin_sectors = (bin_len + DFS_SECTOR_SIZE - 1u) / DFS_SECTOR_SIZE;
    if (2u + 2u * bin_sectors > DFS_TOTAL_SECTORS)
        { free(img); cf_die(0, "BBC .ssd: binary is too large"); }

    /* Catalog: title, two copies of the binary (!BOOT and MANDEL). */
    uint8_t *cat = img;
    memcpy(cat, "CFABRIC", 7);
    dfs_entry(cat, 0, "!BOOT", entry, entry, bin_len, 2u);
    dfs_entry(cat, 1, "MANDEL", entry, entry, bin_len, 2u + bin_sectors);
    cat[0x100 + 4] = 0x00;                             /* sequence number (BCD) */
    cat[0x100 + 5] = 2u * 8u;                          /* last entry offset */
    cat[0x100 + 6] = (uint8_t)((2u << 4) |               /* boot option: RUN */
                              ((DFS_TOTAL_SECTORS >> 8) & 3u));
    cat[0x100 + 7] = (uint8_t)(DFS_TOTAL_SECTORS & 0xffu);

    for (uint32_t copy = 0; copy < 2; copy++) {
        uint32_t off = (2u + copy * bin_sectors) * DFS_SECTOR_SIZE;
        memcpy(img + off, stub, stub_len);
        if (code_len) memcpy(img + off + stub_len, code, code_len);
        if (str_len) memcpy(img + off + stub_len + code_len, str_pool, str_len);
    }

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(img); cf_die(0, "cannot open '%s'", out_path); }
    if (fwrite(img, 1, DFS_IMAGE_SIZE, f) != DFS_IMAGE_SIZE) {
        fclose(f); free(img);
        cf_die(0, "failed writing BBC disk '%s'", out_path);
    }
    fclose(f);
    free(img);
}

void cf_bm_6502_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                      uint32_t entry_off, uint32_t init_off, bool has_init,
                      const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    (void)data_used;
    uint16_t code_base = g_cf.m6502_code_base ? g_cf.m6502_code_base : 0x0810u;
    uint16_t stack_top = g_cf.m6502_stack_top ? g_cf.m6502_stack_top : 0x9FFFu;
    bool is_prg = ends_with(out_path, ".prg");
    bool is_mon = ends_with(out_path, ".mon");
    bool is_ssd = ends_with(out_path, ".ssd");
    bool is_xex = ends_with(out_path, ".xex");
    bool is_nes = ends_with(out_path, ".nes");
    bool is_raw = !is_prg && !ends_with(out_path, ".a2") && !ends_with(out_path, ".a1") &&
                  !is_mon && !is_ssd && !is_xex && !is_nes;

    uint8_t stub[BBC_STUB_SIZE];
    uint32_t stub_len;
    uint32_t rti_off = 0u;
    if (is_xex) {
        stub_len = emit_atari_stub(stub, stack_top, code_base, entry_off, init_off, has_init);
    } else if (is_nes) {
        stub_len = emit_nes_stub(stub, stack_top, code_base, entry_off, init_off, has_init,
                                 &rti_off);
    } else {
        stub_len = emit_startup_stub(stub, stack_top, code_base, entry_off, init_off,
                                     has_init, is_raw, is_ssd);
    }

    if (is_xex) {
        write_atari_xex(out_path, stub, stub_len, code, code_len, str_pool, str_len,
                        code_base);
        return;
    }

    if (is_nes) {
        write_nes_rom(out_path, stub, stub_len, code, code_len, str_pool, str_len, rti_off);
        return;
    }

    if (is_ssd) {
        write_bbc_ssd(out_path, stub, stub_len, code, code_len, str_pool, str_len,
                      (uint16_t)(code_base - stub_len));
        return;
    }

    if (is_mon) {
        /* Wozmon hex format starting at $0300 */
        uint32_t total = stub_len + code_len + str_len;
        uint8_t *img = (uint8_t *)malloc(total);
        if (!img) cf_die(0, "out of memory for .mon");
        memcpy(img, stub, stub_len);
        if (code_len > 0) memcpy(img + stub_len, code, code_len);
        if (str_len > 0) memcpy(img + stub_len + code_len, str_pool, str_len);

        FILE *f = fopen(out_path, "w");
        if (!f) { free(img); cf_die(0, "cannot open '%s'", out_path); }
        uint16_t addr = 0x0300u;
        for (uint32_t i = 0; i < total; i++) {
            if ((i & 7u) == 0u) fprintf(f, "%s%04X:", i ? "\n" : "", (unsigned)(addr + i));
            fprintf(f, " %02X", img[i]);
        }
        fprintf(f, "\n0300R\n");
        fclose(f);
        free(img);
        return;
    }

    FILE *f = fopen(out_path, "wb");
    if (!f) cf_die(0, "cannot open 6502 output '%s'", out_path);

    if (is_prg) {
        /* 2-byte load addr ($0801) + 12-byte BASIC "10 SYS 2061" stub */
        static const uint8_t prg_hdr[14] = {
            0x01, 0x08,                         /* Load address $0801 */
            0x0b, 0x08,                         /* Next BASIC line at $080B */
            0x0a, 0x00,                         /* Line number 10 */
            0x9e,                               /* SYS token */
            '2', '0', '6', '1',                 /* "2061" ($080D) */
            0x00,                               /* End of line */
            0x00, 0x00                          /* End of BASIC program */
        };
        if (fwrite(prg_hdr, 1, sizeof(prg_hdr), f) != sizeof(prg_hdr)) {
            fclose(f); cf_die(0, "failed writing .prg header");
        }
    }

    if (fwrite(stub, 1, stub_len, f) != stub_len ||
        (code_len > 0 && fwrite(code, 1, code_len, f) != code_len) ||
        (str_len > 0 && fwrite(str_pool, 1, str_len, f) != str_len)) {
        fclose(f);
        cf_die(0, "failed writing 6502 output '%s'", out_path);
    }
    fclose(f);
}
