/* ============================================================================
 * CFabric — Bare-Metal Motorola 68000 Image Writers
 *
 *   .prg / .tos : Atari ST GEMDOS executable (28-byte header + PC-relative TEXT + BSS)
 *   .adf        : Commodore Amiga 880 KB bootable floppy (DOS\0 bootblock -> $20000)
 *   .md / .gen  : Sega Genesis / Mega Drive cartridge ROM (SEGA header -> work RAM)
 *   .bin / raw  : Raw 68000 binary loaded at 0x00001000 (tests/backends/68k/m68k_run.c)
 * ============================================================================ */
#include "cfabric_ir.h"
#include "m68k_enc.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void put16be(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void put32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint32_t emit_startup_stub(uint8_t *buf, uint32_t cap,
                                  uint32_t entry_off, uint32_t init_off, bool has_init,
                                  uint8_t target) {
    M68kBuf b = {buf, 0, cap, false};
    uint32_t init_patch = 0, entry_patch = 0;

    if (target == 0u) {
        m68k_movea_l_imm(&b, 0x000F0000u, M68K_SP);
    } else if (target == 2u) {
        m68k_movea_l_imm(&b, 0x0007FFF0u, M68K_SP);
    }

    if (has_init) {
        init_patch = b.off + 2u;
        m68k_bsr_w(&b, 0);
    }
    entry_patch = b.off + 2u;
    m68k_bsr_w(&b, 0);

    if (target == 1u) {
        /* Atari ST GEMDOS Pterm(D0) */
        m68k_move_d_pre_sp(&b, M68K_SZ_W, M68K_D0);
        m68k_move_imm16_pre_sp(&b, 0x004Cu);
        m68k_trap(&b, 1);
    } else if (target == 2u) {
        /* Amiga: idle loop after main() returns */
        m68k_bra_w(&b, -4);
    } else {
        m68k_stop(&b, 0x2700u);
    }

    uint32_t stub_len = b.off;
    if (has_init) {
        int32_t d = (int32_t)(stub_len + init_off) - (int32_t)(init_patch + 2u);
        put16be(buf + init_patch, (uint16_t)(int16_t)d);
    }
    {
        int32_t d = (int32_t)(stub_len + entry_off) - (int32_t)(entry_patch + 2u);
        put16be(buf + entry_patch, (uint16_t)(int16_t)d);
    }
    return stub_len;
}

/* ---- Sega Genesis / Mega Drive cartridge -------------------------------- */

#define GEN_ENTRY      0x00000220u   /* startup stub (vector 4 points here) */
#define GEN_SPIN       0x00000200u   /* exception spin handler */
#define GEN_RAM_BASE   0x00FF0000u   /* 64 KB work RAM */
#define GEN_STACK_TOP  0x00FFFFF0u
#define GEN_ROM_SIZE   0x00100000u   /* pad to 1 MiB */
#define GEN_RAM_LIMIT  0x0000C000u   /* leave the top 16 KB of RAM for the stack */

/* Copy the image from ROM into work RAM and clear the data arena.
 * The ROM is read-only, so code, strings and globals all run from RAM.
 * text_len/bss_len are patched in a second pass once the stub is measured. */
static uint32_t emit_genesis_stub(uint8_t *buf, uint32_t cap,
                                  uint32_t entry_off, uint32_t init_off, bool has_init,
                                  uint32_t text_len, uint32_t bss_len) {
    M68kBuf b = {buf, 0, cap, false};
    uint32_t copy_loop, bne_copy, beq_clear, clear_loop, bne_clear;
    uint32_t init_patch = 0, entry_patch = 0;

    /* MOVE.L #imm,Dn, always the long form (the stub is emitted twice and
     * must not change length when the patched values change). */
    #define STUB_MOVE_L_IMM(v, dn) do { \
        m68k_put16(&b, (uint16_t)(0x203Cu | ((dn) << 9))); \
        m68k_put32(&b, (uint32_t)(v)); \
    } while (0)

    m68k_lea_abs(&b, GEN_ENTRY, M68K_A0);       /* source: this stub in ROM */
    m68k_lea_abs(&b, GEN_RAM_BASE, M68K_A1);    /* destination: work RAM */
    STUB_MOVE_L_IMM(text_len, M68K_D0);
    copy_loop = b.off;
    m68k_move_ind_to_d(&b, M68K_SZ_B, M68K_A0, M68K_D1);
    m68k_move_d_to_ind(&b, M68K_SZ_B, M68K_D1, M68K_A1);
    m68k_addq_l_a(&b, 1, M68K_A0);
    m68k_addq_l_a(&b, 1, M68K_A1);
    m68k_subq_l_d(&b, 1, M68K_D0);
    m68k_bcc_w(&b, M68K_CC_NE, 0);
    bne_copy = b.off - 2u;

    /* Zero the data arena that follows the copied image. */
    STUB_MOVE_L_IMM(bss_len, M68K_D0);
    m68k_tst_l(&b, M68K_D0);
    m68k_bcc_w(&b, M68K_CC_EQ, 0);
    beq_clear = b.off - 2u;
    clear_loop = b.off;
    m68k_moveq(&b, 0, M68K_D1);
    m68k_move_d_to_ind(&b, M68K_SZ_B, M68K_D1, M68K_A1);
    m68k_addq_l_a(&b, 1, M68K_A1);
    m68k_subq_l_d(&b, 1, M68K_D0);
    m68k_bcc_w(&b, M68K_CC_NE, 0);
    bne_clear = b.off - 2u;

    /* Jump to the same offset, now running from RAM. */
    m68k_jmp_abs(&b, GEN_RAM_BASE + b.off + 6u);

    if (has_init) {
        init_patch = b.off + 2u;
        m68k_bsr_w(&b, 0);
    }
    entry_patch = b.off + 2u;
    m68k_bsr_w(&b, 0);
    m68k_bra_w(&b, -4);

    uint32_t stub_len = b.off;
    put16be(buf + bne_copy, (uint16_t)(int16_t)((int32_t)copy_loop - (int32_t)(bne_copy + 2u)));
    put16be(buf + bne_clear, (uint16_t)(int16_t)((int32_t)clear_loop - (int32_t)(bne_clear + 2u)));
    put16be(buf + beq_clear, (uint16_t)(int16_t)((int32_t)(bne_clear + 2u) - (int32_t)(beq_clear + 2u)));
    if (has_init) {
        int32_t d = (int32_t)(stub_len + init_off) - (int32_t)(init_patch + 2u);
        put16be(buf + init_patch, (uint16_t)(int16_t)d);
    }
    {
        int32_t d = (int32_t)(stub_len + entry_off) - (int32_t)(entry_patch + 2u);
        put16be(buf + entry_patch, (uint16_t)(int16_t)d);
    }
    #undef STUB_MOVE_L_IMM
    return stub_len;
}

static void put_field(uint8_t *p, const char *s, uint32_t n) {
    uint32_t i = 0;
    while (s[i] && i < n) { p[i] = (uint8_t)s[i]; i++; }
    while (i < n) p[i++] = ' ';
}

static void write_genesis_rom(const char *out_path,
                              const uint8_t *stub, uint32_t stub_len,
                              const uint8_t *code, uint32_t code_len,
                              const uint8_t *str_pool, uint32_t str_len,
                              uint32_t str_base) {
    uint32_t total = GEN_ENTRY + stub_len + str_base + str_len;
    uint32_t size = GEN_ROM_SIZE;
    while (size < total) size <<= 1;
    uint8_t *rom = (uint8_t *)calloc(1, size);
    if (!rom) cf_die(0, "out of memory allocating Genesis ROM");

    /* 68000 vector table: initial stack, reset entry, spin for everything else. */
    put32be(rom + 0, GEN_STACK_TOP);
    put32be(rom + 4, GEN_ENTRY);
    for (uint32_t i = 2; i < 64u; i++) put32be(rom + i * 4u, GEN_SPIN);
    rom[GEN_SPIN] = 0x60u;      /* bra.s -2 */
    rom[GEN_SPIN + 1u] = 0xFEu;

    /* SEGA ROM header (0x100 - 0x1FF). */
    put_field(rom + 0x100, "SEGA MEGA DRIVE ", 16);
    put_field(rom + 0x110, "(C)CFABRIC 2026", 16);
    put_field(rom + 0x120, "CFABRIC GENESIS DEMO", 48);
    put_field(rom + 0x150, "CFABRIC GENESIS DEMO", 48);
    put_field(rom + 0x180, "GM 00000000-00", 16);
    put_field(rom + 0x190, "J", 16);            /* joypad support */
    put32be(rom + 0x1A0, 0x00000000u);          /* ROM start */
    put32be(rom + 0x1A4, size - 1u);            /* ROM end */
    put32be(rom + 0x1A8, GEN_RAM_BASE);         /* RAM start */
    put32be(rom + 0x1AC, 0x00FFFFFFu);          /* RAM end */
    put_field(rom + 0x1B0, "", 12);             /* no SRAM */
    put_field(rom + 0x1BC, "", 12);             /* no modem */
    put_field(rom + 0x1C8, "", 40);             /* notes */
    put_field(rom + 0x1F0, "JUE", 16);          /* region */

    memcpy(rom + GEN_ENTRY, stub, stub_len);
    memcpy(rom + GEN_ENTRY + stub_len, code, code_len);
    if (str_len && str_pool)
        memcpy(rom + GEN_ENTRY + stub_len + str_base, str_pool, str_len);

    /* Header checksum: 16-bit sum of the words from 0x200 to the end. */
    uint32_t sum = 0;
    for (uint32_t i = 0x200u; i < size; i += 2u)
        sum += ((uint32_t)rom[i] << 8) | (uint32_t)rom[i + 1u];
    put16be(rom + 0x18E, (uint16_t)sum);

    bool ok = cf_write_file(out_path, rom, size);
    free(rom);
    if (!ok) cf_die(0, "cannot write '%s'", out_path);
}

static void write_amiga_bootblock(uint8_t *adf, uint32_t load_bytes) {
    memset(adf, 0, 1024u);
    adf[0] = 'D'; adf[1] = 'O'; adf[2] = 'S'; adf[3] = 0;
    put32be(adf + 8, 880u); /* root block */

    uint32_t p = 12u;
    /* MOVE.W #2, 28(A1) : CMD_READ */
    put16be(adf + p, 0x337Cu); p += 2;
    put16be(adf + p, 2u);      p += 2;
    put16be(adf + p, 28u);     p += 2;
    /* MOVE.L #load_bytes, 36(A1) : io_Length */
    put16be(adf + p, 0x237Cu); p += 2;
    put32be(adf + p, load_bytes); p += 4;
    put16be(adf + p, 36u);     p += 2;
    /* MOVE.L #$00020000, 40(A1) : io_Data */
    put16be(adf + p, 0x237Cu); p += 2;
    put32be(adf + p, 0x00020000u); p += 4;
    put16be(adf + p, 40u);     p += 2;
    /* MOVE.L #1024, 44(A1) : io_Offset */
    put16be(adf + p, 0x237Cu); p += 2;
    put32be(adf + p, 1024u);   p += 4;
    put16be(adf + p, 44u);     p += 2;
    /* JSR -456(A6) : DoIO */
    put16be(adf + p, 0x4EAEu); p += 2;
    put16be(adf + p, 0xFE38u); p += 2;
    /* JMP $00020000 */
    put16be(adf + p, 0x4EF9u); p += 2;
    put32be(adf + p, 0x00020000u); p += 4;

    /* Compute Amiga bootblock checksum (1's complement sum over 256 longwords == 0xFFFFFFFF) */
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 1024u; i += 4u) {
        uint32_t w = ((uint32_t)adf[i] << 24) | ((uint32_t)adf[i + 1] << 16) |
                     ((uint32_t)adf[i + 2] << 8) | (uint32_t)adf[i + 3];
        uint32_t next = sum + w;
        if (next < sum) next++;
        sum = next;
    }
    put32be(adf + 4, ~sum);
}

void cf_bm_68k_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                     uint32_t entry_off, uint32_t init_off, bool has_init,
                     const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    uint8_t stub[128];
    uint32_t str_base = (code_len + 1u) & ~1u;
    uint32_t str_end  = (str_base + str_len + 3u) & ~3u;
    uint32_t bss_len  = (data_used + 3u) & ~3u;

    if (g_cf.m68k_target == 3u) {
        /* Sega Genesis / Mega Drive cartridge ROM. */
        uint32_t stub_len = emit_genesis_stub(stub, sizeof(stub), entry_off, init_off, has_init,
                                              0u, 0u);
        uint32_t text_len = stub_len + str_end;
        if (text_len + bss_len > GEN_RAM_LIMIT)
            cf_die(0, "Genesis image (%u bytes) does not fit in work RAM with a stack",
                   text_len + bss_len);
        uint32_t stub_len2 = emit_genesis_stub(stub, sizeof(stub), entry_off, init_off, has_init,
                                              text_len, bss_len);
        if (stub_len2 != stub_len) cf_die(0, "internal: Genesis stub length changed");
        write_genesis_rom(out_path, stub, stub_len, code, code_len, str_pool, str_len, str_base);
        return;
    }

    uint32_t stub_len = emit_startup_stub(stub, sizeof(stub), entry_off, init_off, has_init,
                                          g_cf.m68k_target);
    uint32_t text_len = stub_len + str_end;

    if (g_cf.m68k_target == 2u) {
        /* Commodore Amiga 880 KB bootable .adf */
        const uint32_t adf_size = 901120u;
        uint32_t payload_sectors = ((text_len + 511u) & ~511u);
        if (1024u + payload_sectors > adf_size)
            cf_die(0, "68000 Amiga payload exceeds 880 KB floppy capacity");
        uint8_t *adf = (uint8_t *)calloc(1, adf_size);
        if (!adf) cf_die(0, "out of memory allocating ADF image");
        write_amiga_bootblock(adf, payload_sectors);
        memcpy(adf + 1024u, stub, stub_len);
        memcpy(adf + 1024u + stub_len, code, code_len);
        if (str_len && str_pool)
            memcpy(adf + 1024u + stub_len + str_base, str_pool, str_len);
        bool ok = cf_write_file(out_path, adf, adf_size);
        free(adf);
        if (!ok) cf_die(0, "cannot write '%s'", out_path);
        return;
    }

    if (g_cf.m68k_target == 1u) {
        /* Atari ST GEMDOS .prg / .tos */
        uint32_t total = 28u + text_len + 4u;
        uint8_t *img = (uint8_t *)calloc(1, total);
        if (!img) cf_die(0, "out of memory allocating Atari ST PRG");
        put16be(img + 0,  0x601Au);
        put32be(img + 2,  text_len);
        put32be(img + 6,  0u);
        put32be(img + 10, bss_len);
        put32be(img + 14, 0u);
        put32be(img + 18, 0u);
        put32be(img + 22, 0u);
        put16be(img + 26, 0u);
        memcpy(img + 28u, stub, stub_len);
        memcpy(img + 28u + stub_len, code, code_len);
        if (str_len && str_pool)
            memcpy(img + 28u + stub_len + str_base, str_pool, str_len);
        /* 4-byte 0x00000000 empty relocation table already zeroed */
        bool ok = cf_write_file(out_path, img, total);
        free(img);
        if (!ok) cf_die(0, "cannot write '%s'", out_path);
        return;
    }

    /* Raw 68000 binary */
    uint8_t *img = (uint8_t *)calloc(1, text_len);
    if (!img) cf_die(0, "out of memory allocating 68000 binary");
    memcpy(img, stub, stub_len);
    memcpy(img + stub_len, code, code_len);
    if (str_len && str_pool)
        memcpy(img + stub_len + str_base, str_pool, str_len);
    bool ok = cf_write_file(out_path, img, text_len);
    free(img);
    if (!ok) cf_die(0, "cannot write '%s'", out_path);
}
