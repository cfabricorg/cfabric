/* ============================================================================
 * Sega Genesis / Mega Drive (M68000) bring-up test - 320x224 colour bars
 *
 * Build:  ./cfabric --arch=genesis -o build/genesis/hello.md examples/genesis_hello.c
 * Run:    load build/genesis/hello.md in a Genesis emulator
 *
 * The ROM boots from the cartridge, copies itself into work RAM and draws
 * sixteen solid-colour tiles in a vertical-bar tilemap on plane A (H40,
 * the standard 320-pixel mode).  If the bars show, the boot path and the VDP
 * setup are correct; a blank screen points at the boot/image side rather than
 * at a drawing routine.
 * ============================================================================ */

static volatile unsigned short *vdp_data = (volatile unsigned short *)0xC00000u;
static volatile unsigned short *vdp_ctrl = (volatile unsigned short *)0xC00004u;

/* VDP register write: 100 rrrr vvvvvvvv. */
static void vdp_reg(int reg, int val) {
    *vdp_ctrl = (unsigned short)(0x8000 | (reg << 8) | val);
}

/* VRAM write address: CD=01, then the top address bits. */
static void vdp_vram(unsigned int addr) {
    *vdp_ctrl = (unsigned short)(0x4000 | (addr & 0x3FFFu));
    *vdp_ctrl = (unsigned short)((addr >> 14) & 3u);
}

/* CRAM (palette) write address: CD=11. */
static void vdp_cram(unsigned int addr) {
    *vdp_ctrl = (unsigned short)(0xC000 | (addr & 0x3Eu));
    *vdp_ctrl = 0;
}

/* VSRAM (vertical scroll) write address: CD=01 with the 0x10 marker. */
static void vdp_vsram(unsigned int addr) {
    *vdp_ctrl = (unsigned short)(0x4000 | (addr & 0x3Fu));
    *vdp_ctrl = 0x0010;
}

/* Genesis colour: 0000 BBB0 GGG0 RRR0. */
static unsigned short color(int i) {
    int r = 0, g = 0, b = 0;
    if (i <= 0) return 0;
    if (i <= 5) b = i + 2;                            /* blue ramp */
    else if (i <= 9) { b = 7; g = (i - 5) * 2 - 1; }  /* cyan */
    else if (i <= 12) { g = 7; r = (i - 9) * 2; }     /* yellow to red */
    else { r = 7; g = 15 - i; b = i - 12; }           /* red to magenta */
    return (unsigned short)((b << 9) | (g << 5) | (r << 1));
}

static void vdp_init(void) {
    vdp_reg(0x00, 0x04);   /* no HV latch, no H interrupt */
    vdp_reg(0x01, 0x04);   /* mode 5, display off while we fill VRAM */
    vdp_reg(0x02, 0x30);   /* plane A  = 0xC000 */
    vdp_reg(0x03, 0x00);
    vdp_reg(0x04, 0x07);   /* plane B  = 0xE000 */
    vdp_reg(0x05, 0x78);   /* sprites  = 0xF000 */
    vdp_reg(0x06, 0x00);
    vdp_reg(0x07, 0x00);   /* background colour */
    vdp_reg(0x0A, 0x00);
    vdp_reg(0x0B, 0x00);
    vdp_reg(0x0C, 0x01);   /* H40 (320 pixels), no shadow/interlace */
    vdp_reg(0x0D, 0x00);
    vdp_reg(0x0E, 0x00);
    vdp_reg(0x0F, 0x02);   /* auto-increment 2 */
    vdp_reg(0x10, 0x01);   /* plane size 64x32 (40 visible cells per row) */
    vdp_reg(0x11, 0x00);
    vdp_reg(0x12, 0x00);
}

int main(void) {
    int i, x, y;

    vdp_init();

    /* VSRAM is undefined at power-up: clear the vertical scroll entries. */
    for (i = 0; i < 40; i++) {
        vdp_vsram(i * 2);
        *vdp_data = 0;
    }

    vdp_cram(0);
    for (i = 0; i < 16; i++) *vdp_data = color(i);

    /* Sixteen solid tiles, one per palette entry (chunky 4bpp: one nibble
     * per pixel, high nibble = left pixel, so a solid tile is 0xiiii). */
    vdp_vram(0);
    for (i = 0; i < 16; i++) {
        for (y = 0; y < 8; y++) {
            *vdp_data = (unsigned short)(i * 0x1111);
            *vdp_data = (unsigned short)(i * 0x1111);
        }
    }

    /* Plane A: a vertical bar per 8-pixel column (64-cell stride, only the
     * first 40 cells are visible in H40). */
    vdp_vram(0xC000);
    for (y = 0; y < 28; y++)
        for (x = 0; x < 64; x++)
            *vdp_data = (unsigned short)((x < 40) ? (x & 15) : 0);

    vdp_reg(0x01, 0x74);   /* display on, vblank interrupt */
    return 0;
}
