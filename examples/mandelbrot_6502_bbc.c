/* ============================================================================
 * BBC Micro Model B Mode 5 (160x256, 4 colours) Mandelbrot
 *
 * Screen RAM: 10 KB at 0x5800.  The 6845/Video ULA address mapping is
 * character-cell based: each 8-byte cell holds the 8 scanlines of one
 * character position:
 *
 *   addr = 0x5800 + (y >> 3) * 320 + bx * 8 + (y & 7)
 *
 * Mode 5 packs four 2-bit pixels per byte.  Bits 7..4 carry the low pixel
 * bits for pixels 0..3, bits 3..0 the high bits:
 *   pixel 0 = (b7 << 1) | b3, pixel 1 = (b6 << 1) | b2,
 *   pixel 2 = (b5 << 1) | b1, pixel 3 = (b4 << 1) | b0
 *
 *   ./cfabric --arch=6502 -o mandel_bbc.ssd examples/mandelbrot_6502_bbc.c
 * ============================================================================ */

#define MAX_ITER 16

static int mandel_iter(int cx, int cy) {
    int x = 0;
    int y = 0;
    int iter = 0;
    while (iter < MAX_ITER) {
        /* Keep x*x inside signed 16-bit range on the 6502. */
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
    int cx = -80 + x;
    int it = mandel_iter(cx, cy);
    if (it >= MAX_ITER) return 0;
    int col = 1 + (it % 3);
    return col;
}

int main(void) {
    volatile unsigned char *screen = (volatile unsigned char *)0x5800;

    /* The set is symmetric about the real axis: draw 128 lines and mirror. */
    int row = 0;
    while (row < 16) {
        int line = 0;
        while (line < 8) {
            int y = (row << 3) + line;
            int my = 255 - y;
            int cy = -64 + (y >> 1);
            int bx = 0;
            while (bx < 40) {
                int p0 = pixel((bx << 2) + 0, cy);
                int p1 = pixel((bx << 2) + 1, cy);
                int p2 = pixel((bx << 2) + 2, cy);
                int p3 = pixel((bx << 2) + 3, cy);
                int val = 0;
                if (p0 & 1) val = val | 0x08;
                if (p0 & 2) val = val | 0x80;
                if (p1 & 1) val = val | 0x04;
                if (p1 & 2) val = val | 0x40;
                if (p2 & 1) val = val | 0x02;
                if (p2 & 2) val = val | 0x20;
                if (p3 & 1) val = val | 0x01;
                if (p3 & 2) val = val | 0x10;
                screen[row * 320 + bx * 8 + line] = (unsigned char)val;
                screen[(my >> 3) * 320 + bx * 8 + (my & 7)] = (unsigned char)val;
                bx = bx + 1;
            }
            line = line + 1;
        }
        row = row + 1;
    }

    while (1) {}
    return 0;
}
