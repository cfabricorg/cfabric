/* ============================================================================
 * Sega Genesis / Mega Drive (M68000) Mandelbrot - 320x224, VDP plane A
 *
 * Build:  ./cfabric --arch=genesis -o build/genesis/mandel.md examples/mandelbrot_genesis.c
 * Run:    load build/genesis/mandel.md in a Genesis emulator
 *
 * The 68000 has no FPU, so the iteration is Q4.12 fixed point (like the PS1
 * and N64 examples).  The VDP is tile based: each 8x8 tile is computed once,
 * packed as chunky 4bpp nibbles, and streamed to VRAM in order; plane A then
 * references the tiles in a 40x28 grid (H40, the standard 320-pixel mode).
 * The tilemap and display are set up first, so the picture appears tile by
 * tile as it is computed.
 * ============================================================================ */

static volatile unsigned short *vdp_data = (volatile unsigned short *)0xC00000u;
static volatile unsigned short *vdp_ctrl = (volatile unsigned short *)0xC00004u;

#define WIDTH    320
#define HEIGHT   224
#define FIX      12
#define ONE      (1 << FIX)
#define MAX_ITER 24

static void vdp_reg(int reg, int val) {
    *vdp_ctrl = (unsigned short)(0x8000 | (reg << 8) | val);
}

static void vdp_vram(unsigned int addr) {
    *vdp_ctrl = (unsigned short)(0x4000 | (addr & 0x3FFFu));
    *vdp_ctrl = (unsigned short)((addr >> 14) & 3u);
}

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
    vdp_reg(0x00, 0x04);
    vdp_reg(0x01, 0x04);   /* mode 5, display off while we fill VRAM */
    vdp_reg(0x02, 0x30);   /* plane A  = 0xC000 */
    vdp_reg(0x03, 0x00);
    vdp_reg(0x04, 0x07);   /* plane B  = 0xE000 */
    vdp_reg(0x05, 0x78);   /* sprites  = 0xF000 */
    vdp_reg(0x06, 0x00);
    vdp_reg(0x07, 0x00);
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

/* Number of iterations before escaping, capped at MAX_ITER. */
static int mandel(int cx, int cy) {
    int zx = 0, zy = 0, i = 0;
    while (i < MAX_ITER) {
        int zx2 = (zx * zx) >> FIX;
        int zy2 = (zy * zy) >> FIX;
        if (zx2 + zy2 > 4 * ONE) break;
        int zxy = (zx * zy) >> FIX;
        zx = zx2 - zy2 + cx;
        zy = zxy + zxy + cy;
        i++;
    }
    return i;
}

int main(void) {
    int tx, ty, px, py, x, y;
    int step = (3 * ONE) / WIDTH;          /* 3.0 across 320 pixels */
    int cx0 = -(2200 * ONE) / 1000;        /* -2.2 */
    int cy0 = -(1125 * ONE) / 1000;        /* -1.125 */

    vdp_init();

    /* VSRAM is undefined at power-up: clear the vertical scroll entries. */
    for (x = 0; x < 40; x++) {
        vdp_vsram(x * 2);
        *vdp_data = 0;
    }

    vdp_cram(0);
    for (x = 0; x < 16; x++) *vdp_data = color(x);

    /* Plane A references each tile once (64-cell stride, 40 visible cells),
     * then the display is enabled before the tiles are drawn so the image
     * appears progressively instead of after a long black screen. */
    vdp_vram(0xC000);
    for (y = 0; y < 28; y++)
        for (x = 0; x < 64; x++)
            *vdp_data = (unsigned short)((x < 40) ? (y * 40 + x) : 0);
    vdp_reg(0x01, 0x74);   /* display on, vblank interrupt */

    /* Tiles 0..1119 in order: 8x8 pixels packed as chunky 4bpp nibbles,
     * two pixels per byte (high nibble = left pixel). */
    vdp_vram(0);
    for (ty = 0; ty < 28; ty++) {
        for (tx = 0; tx < 40; tx++) {
            for (py = 0; py < 8; py++) {
                int w0 = 0, w1 = 0;
                for (px = 0; px < 8; px++) {
                    int it = mandel(cx0 + (tx * 8 + px) * step,
                                    cy0 + (ty * 8 + py) * step);
                    int c = (it >= MAX_ITER) ? 0 : 1 + (it % 15);
                    if (px < 4) w0 = (w0 << 4) | c;
                    else        w1 = (w1 << 4) | c;
                }
                *vdp_data = (unsigned short)w0;
                *vdp_data = (unsigned short)w1;
            }
        }
    }
    return 0;
}
