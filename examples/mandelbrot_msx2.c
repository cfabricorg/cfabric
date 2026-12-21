/* ============================================================================
 * MSX2 (V9938) SCREEN 5 / GRAPHIC 4 Mandelbrot: 256x212, 16 colours
 *
 *   bitmap  : VRAM 0x0000, addr = y * 128 + x / 2
 *             high nibble = even x, low nibble = odd x
 *   ports   : 0x98 VRAM data, 0x99 address/register,
 *             0x9A palette data, 0x9B indirect register
 *
 *   ./cfabric --msx2 -o mandel_msx2.rom examples/mandelbrot_msx2.c
 *   ./cfabric --msx2 -o mandel_msx2.dsk examples/mandelbrot_msx2.c
 * ============================================================================ */

void outp(int port, int val);

#define MAX_ITER 16
#define SCREEN_H 212

static void vdp_reg(int reg, int val) {
    outp(0x99, val);
    outp(0x99, 0x80 | reg);
}

static void vdp_addr(int addr) {
    outp(0x99, addr & 0xff);
    outp(0x99, ((addr >> 8) & 0x3f) | 0x40);
}

static void set_pal(int idx, int r, int g, int b) {
    vdp_reg(16, idx);            /* palette pointer */
    outp(0x9A, (r << 4) | b);    /* red + blue */
    outp(0x9A, g);              /* green */
}

static int mandel_iter(int cx, int cy) {
    int x = 0;
    int y = 0;
    int iter = 0;
    while (iter < MAX_ITER) {
        /* Keep x*x inside signed 16-bit range on the Z80. */
        if (x > 128 || x < -128 || y > 128 || y < -128) break;
        int xx = (x * x) >> 6;
        int yy = (y * y) >> 6;
        if (xx + yy > 256) break;
        int xy = (x * y) >> 5;
        x = xx - yy + cx;
        y = xy + cy;
        iter = iter + 1;
    }
    return iter;
}

static int pixel(int x, int cy) {
    int cx = -96 + (x >> 1) + (x >> 3); /* x * 5 / 8 */
    int it = mandel_iter(cx, cy);
    if (it >= MAX_ITER) return 0;
    if (it > 14) return 15;
    return 1 + it;
}

int main(void) {
    /* SCREEN 5 (GRAPHIC 4): R#0 bits 3-1 = 011, R#1 bits 4-3 = 00. */
    vdp_reg(0, 0x06);
    vdp_reg(1, 0x00);            /* display off while we draw */
    vdp_reg(2, 0x1F);            /* bitmap base 0x0000, vertical mask */
    vdp_reg(3, 0x00);
    vdp_reg(4, 0x00);
    vdp_reg(5, 0xEF);            /* sprite attribute table = 0x7600 */
    vdp_reg(6, 0x00);
    vdp_reg(7, 0x00);            /* border = black */
    vdp_reg(8, 0x00);
    vdp_reg(9, 0x80);            /* 212 lines */
    vdp_reg(10, 0x00);
    vdp_reg(11, 0x00);
    vdp_reg(12, 0x00);
    vdp_reg(13, 0x00);
    vdp_reg(14, 0x00);           /* VRAM address high bits */
    vdp_reg(15, 0x00);
    vdp_reg(16, 0x00);
    vdp_reg(17, 0x00);
    vdp_reg(18, 0x00);
    vdp_reg(19, 0x00);
    vdp_reg(20, 0x00);
    vdp_reg(21, 0x00);
    vdp_reg(22, 0x00);
    vdp_reg(23, 0x00);           /* vertical scroll */

    /* Palette: black for the set, a blue-to-white ramp for the bands. */
    set_pal(0, 0, 0, 0);
    int i = 1;
    while (i < 16) {
        set_pal(i, i >> 1, i >> 2, 7 - (i >> 1));
        i = i + 1;
    }

    /* Terminate the sprite list at 0x7600. */
    vdp_addr(0x7600);
    outp(0x98, 0xD0);

    int y = 0;
    while (y < SCREEN_H) {
        int cy = -66 + (y >> 1) + (y >> 3); /* y * 5 / 8 */
        vdp_addr(y * 128);
        int xb = 0;
        while (xb < 128) {
            int c0 = pixel(xb << 1, cy);
            int c1 = pixel((xb << 1) + 1, cy);
            outp(0x98, (c0 << 4) | c1);
            xb = xb + 1;
        }
        y = y + 1;
    }

    vdp_reg(1, 0x40);            /* display on */
    return 0;
}
