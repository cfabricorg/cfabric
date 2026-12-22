/* ============================================================================
 * CFabric - Vectrex cartridge writer (Motorola 6809)
 *
 * The output is a GCE-format cartridge: a header the Vectrex BIOS recognizes
 * followed by the entry point.  The BIOS jumps to the byte after the header's
 * terminating zero, so the startup stub lives there and the compiled code
 * starts at a fixed offset (M6809_CODE_ORG).
 *
 * Header (20 bytes):
 *   "g GCE 1982" 0x80     copyright line, 0x80 terminated
 *   00 00                music pointer (none)
 *   20 20 00 00          title line height/width and y/x position
 *   'M' 0x80             title text and terminator
 *   00                   end of title
 *
 * Startup stub (28 bytes):
 *   LDS #$CBFF           stack at the top of the 1 KiB RAM
 *   LDA #$D0; TFR A,DP   direct page = VIA
 *   LDX #$C800           clear the global arena
 *   loop: CLR ,X+ ; CMPX #$C800+data_used ; BNE loop
 *   JSR init (or NOPs)
 *   JSR main
 *   SWI
 *
 * Code and the string pool live in cartridge ROM ($0000-$7FFF).  Writable
 * globals live in RAM at $C800 and are initialized at run time, so the ROM
 * image only carries code and strings.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "m6809_enc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define M6809_ENTRY_OFF 0x14u
#define M6809_CODE_ORG  0x30u
#define M6809_DATA_BASE 0xC880u
#define M6809_STACK_TOP 0xCBEAu
#define M6809_STACK_RESERVE 0x100u
#define M6809_ROM_END   0x8000u

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
}

void cf_bm_6809_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                      uint32_t entry_off, uint32_t init_off, bool has_init,
                      const uint8_t *str_pool, uint32_t str_len, uint32_t data_used) {
    uint32_t str_base = (M6809_CODE_ORG + code_len + 1u) & ~1u;
    uint32_t end      = str_base + str_len;

    if (end > M6809_ROM_END)
        cf_die(0, "6809: cartridge image is %u bytes; it must end below 0x%04x",
               end, M6809_ROM_END);
    if (data_used + M6809_STACK_RESERVE > (M6809_STACK_TOP - M6809_DATA_BASE))
        cf_die(0, "6809: %u bytes of globals leave too little Vectrex RAM for the stack",
               data_used);

    uint8_t *img = (uint8_t *)calloc(end ? end : 1u, 1u);
    if (!img) cf_die(0, "6809: out of memory for the cartridge image");

    /* --- Header ---------------------------------------------------------- */
    uint8_t *h = img;
    memcpy(h, "g GCE 1982", 10);
    h[10] = 0x80;
    put16(h + 11, 0x0000);      /* music pointer */
    h[13] = 0x20; h[14] = 0x20; h[15] = 0x00; h[16] = 0x00;
    h[17] = 'M';
    h[18] = 0x80;
    h[19] = 0x00;
    if (M6809_ENTRY_OFF != 20u) cf_die(0, "6809: internal header size mismatch");

    /* --- Startup stub ---------------------------------------------------- */
    M6809Buf b = { img + M6809_ENTRY_OFF, 0, 64 };
    m6809_op2_imm16(&b, M68092_LDS, M6809_STACK_TOP);  /* LDS #stack */
    m6809_op_imm8(&b, M6809_LDA, 0xD0);
    m6809_tfr(&b, M6809_R_A, M6809_R_DP);
    m6809_op_imm16(&b, M6809_LDX, M6809_DATA_BASE);
    if (data_used) {
        uint32_t loop = b.off;
        m6809_emit8(&b, 0x6Fu);                       /* CLR */
        m6809_emit_idx_mode(&b, M6809_X, 0x0);        /* ,X+ */
        m6809_op_imm16(&b, M6809_CMPX, (uint16_t)(M6809_DATA_BASE + data_used));
        int32_t rel = (int32_t)loop - (int32_t)(b.off + 2);
        m6809_branch(&b, M6809_BNE, (int8_t)rel);
    } else {
        for (int i = 0; i < 7; i++) m6809_emit8(&b, M6809_NOP);
    }
    /* Vec_Misc_Count must be zero for Moveto_d/Draw_Line_d to draw one vector. */
    m6809_unary_ext(&b, M6809_U_CLR, 0xC823u);
    if (has_init) {
        m6809_emit8(&b, 0xBD);                        /* JSR extended */
        m6809_emit16(&b, (uint16_t)(M6809_CODE_ORG + init_off));
    } else {
        m6809_emit8(&b, M6809_NOP);
        m6809_emit8(&b, M6809_NOP);
        m6809_emit8(&b, M6809_NOP);
    }
    m6809_emit8(&b, 0xBD);                            /* JSR main */
    m6809_emit16(&b, (uint16_t)(M6809_CODE_ORG + entry_off));
    m6809_emit8(&b, M6809_SWI);
    while (M6809_ENTRY_OFF + b.off < M6809_CODE_ORG) m6809_emit8(&b, M6809_NOP);
    if (M6809_ENTRY_OFF + b.off != M6809_CODE_ORG)
        cf_die(0, "6809: internal stub size mismatch (%u)", b.off);

    /* --- Code and strings ------------------------------------------------ */
    if (code_len) {
        memcpy(img + M6809_CODE_ORG, code, code_len);
        cf_m6809_patch_data(img + M6809_CODE_ORG, (uint16_t)str_base, M6809_DATA_BASE);
    }
    if (str_len) memcpy(img + str_base, str_pool, str_len);

    FILE *f = fopen(out_path, "wb");
    if (!f) {
        free(img);
        cf_die(0, "cannot open '%s': %s", out_path, strerror(errno));
    }
    bool ok = end == 0u || fwrite(img, 1, end, f) == end;
    if (fclose(f) != 0) ok = false;
    free(img);
    if (!ok) cf_die(0, "failed writing Vectrex cartridge '%s'", out_path);
}
