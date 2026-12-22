/* ============================================================================
 * CFabric - WDC 65C816 / SNES binary emitter: LoROM .sfc cartridge or raw .bin
 *
 * LoROM layout: each 32K bank $80+n:8000-$FFFF maps to file block n*32K.  The
 * program (32-byte stub + code + strings) starts at $80:8000 = file offset 0,
 * the internal header sits at $80:FFC0 (file 0x7FC0) and the vectors at
 * $80:FFE4-$FFFF (file 0x7FE4-0x7FFF).
 * ============================================================================ */
#include "cfabric_ir.h"
#include "m6502_enc.h"
#include "w65816_enc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SNES_ROM_SIZE     (256u * 1024u)
#define SNES_HEADER_OFF   0x7FC0u
#define SNES_VECTORS_OFF  0x7FE4u
#define SNES_STUB_SIZE    32u

static bool sfc_ends_with(const char *s, const char *suf) {
    size_t sl = strlen(s), xl = strlen(suf);
    return sl >= xl && strcmp(s + sl - xl, suf) == 0;
}

/* SNES reset: leave emulation mode, select 16-bit A/X/Y, put the hardware
 * stack in page 1, direct page at 0, then call init/main.  The trailing RTI is
 * the target of every interrupt vector. */
static uint32_t emit_snes_stub(uint8_t *stub, uint16_t code_base, uint16_t stack_top,
                               uint32_t entry_off, uint32_t init_off, bool has_init,
                               uint32_t *rti_off) {
    M6502Buf b = { stub, 0, SNES_STUB_SIZE };
    uint16_t stub_addr = (uint16_t)(code_base - SNES_STUB_SIZE);
    /* Reset leaves S = $01FF (page 1) and D = $0000, which the runtime keeps.
     * Right after XCE the m/x flags are still 1, so the stack pointer can be
     * initialised with 8-bit immediates before switching to 16-bit. */
    m6502_sei(&b);
    m6502_clc(&b);
    w65_xce(&b);                /* native mode */
    m6502_lda_imm(&b, (uint8_t)(stack_top & 0xffu));
    m6502_sta_zp(&b, 0x0Au);     /* ZP_SP */
    m6502_lda_imm(&b, (uint8_t)(stack_top >> 8));
    m6502_sta_zp(&b, 0x0Bu);
    w65_rep_imm(&b, 0x30u);      /* 16-bit A/X/Y */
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
    while (b.off < SNES_STUB_SIZE) m6502_nop(&b);
    return SNES_STUB_SIZE;
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)(v >> 8);
}

void cf_bm_65816_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                       uint32_t entry_off, uint32_t init_off, bool has_init,
                       const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    (void)data_used;
    uint16_t code_base = g_cf.m6502_code_base ? g_cf.m6502_code_base : 0x8020u;
    uint16_t stack_top = g_cf.m6502_stack_top ? g_cf.m6502_stack_top : 0x1FFFu;
    uint8_t stub[SNES_STUB_SIZE];
    uint32_t rti_off = 0;
    uint32_t stub_len = emit_snes_stub(stub, code_base, stack_top, entry_off, init_off,
                                      has_init, &rti_off);
    uint32_t total = stub_len + code_len + str_len;

    if (!sfc_ends_with(out_path, ".sfc")) {
        /* Raw image: stub + code + strings, loaded at $8000. */
        FILE *f = fopen(out_path, "wb");
        if (!f) cf_die(0, "cannot open 65816 output '%s'", out_path);
        bool ok = fwrite(stub, 1, stub_len, f) == stub_len &&
                  (code_len == 0 || fwrite(code, 1, code_len, f) == code_len) &&
                  (str_len == 0 || fwrite(str_pool, 1, str_len, f) == str_len);
        fclose(f);
        if (!ok) cf_die(0, "failed writing 65816 output '%s'", out_path);
        return;
    }

    if (total > SNES_HEADER_OFF) cf_die(0, "SNES: program is too large (%u bytes)", (unsigned)total);

    uint8_t *rom = (uint8_t *)malloc(SNES_ROM_SIZE);
    if (!rom) cf_die(0, "out of memory for SNES ROM");
    memset(rom, 0xFF, SNES_ROM_SIZE);
    memcpy(rom, stub, stub_len);
    if (code_len) memcpy(rom + stub_len, code, code_len);
    if (str_len) memcpy(rom + stub_len + code_len, str_pool, str_len);

    /* Internal header at $80:FFC0 (file 0x7FC0). */
    uint8_t *h = rom + SNES_HEADER_OFF;
    memset(h, 0, 0x20);
    memcpy(h, "CFABRIC SNES", 12);
    h[0x15] = 0x20;            /* map mode: LoROM, no extra hardware */
    h[0x16] = 0x00;            /* cartridge type: ROM only */
    h[0x17] = 0x08;            /* ROM size: 256K */
    h[0x18] = 0x00;            /* SRAM size */
    h[0x19] = 0x01;            /* country: USA (NTSC) */
    h[0x1A] = 0x00;            /* license */
    h[0x1B] = 0x00;            /* version */

    /* Vectors: RESET -> $8000, everything else -> the stub's RTI. */
    uint8_t *v = rom + SNES_VECTORS_OFF;
    uint16_t rti = (uint16_t)(0x8000u + rti_off);
    put16(v + 0x00, rti);       /* COP (native) */
    put16(v + 0x02, rti);       /* BRK (native) */
    put16(v + 0x04, rti);       /* ABORT */
    put16(v + 0x06, rti);       /* NMI (native) */
    put16(v + 0x0A, rti);       /* IRQ (native) */
    put16(v + 0x10, rti);       /* COP (emulation) */
    put16(v + 0x12, rti);       /* BRK (emulation) */
    put16(v + 0x14, rti);       /* ABORT */
    put16(v + 0x16, rti);       /* NMI (emulation) */
    put16(v + 0x18, 0x8000u);   /* RESET */
    put16(v + 0x1A, rti);       /* IRQ (emulation) */

    /* Checksum over the whole ROM with the checksum fields zeroed. */
    uint32_t sum = 0;
    for (uint32_t i = 0; i < SNES_ROM_SIZE; i++) {
        if (i >= SNES_HEADER_OFF + 0x1C && i < SNES_HEADER_OFF + 0x20) continue;
        sum += rom[i];
    }
    uint16_t checksum = (uint16_t)(sum + 0x1FEu);
    put16(h + 0x1C, (uint16_t)~checksum);
    put16(h + 0x1E, checksum);

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(rom); cf_die(0, "cannot open '%s'", out_path); }
    bool ok = fwrite(rom, 1, SNES_ROM_SIZE, f) == SNES_ROM_SIZE;
    fclose(f);
    free(rom);
    if (!ok) cf_die(0, "failed writing SNES ROM '%s'", out_path);
}
