/* ============================================================================
 * Atari 800 / ANTIC Mode 8 (320x192, 1 bpp) Mandelbrot (6502)
 *   - $5000..$507F: display list (3 blank rows, 24 Mode 8 rows, JVB)
 *   - $5200..$6DFF: ANTIC Mode 8 screen memory (7680 bytes, MSB = leftmost)
 *   - $D400 DMACTL, $D016-$D01A GTIA colour registers
 *   ./cfabric --arch=6502 -o mandel_atari.xex examples/mandelbrot_6502_atari800.c
 * ============================================================================ */

#define MAX_ITER 32

/* Q6 fixed point.  The |x|/|y| guard keeps x*x and y*y inside 16 bits. */
static int mandel_iter(int cx, int cy) {
    int x = 0;
    int y = 0;
    int iter = 0;
    while (iter < MAX_ITER) {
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

int main(void) {
    volatile unsigned char *dl     = (volatile unsigned char *)0x5000;
    volatile unsigned char *screen = (volatile unsigned char *)0x5200;
    volatile unsigned char *sdlstl = (volatile unsigned char *)0x0230;
    volatile unsigned char *sdlsth = (volatile unsigned char *)0x0231;
    volatile unsigned char *dmactl = (volatile unsigned char *)0xD400;
    volatile unsigned char *nmien  = (volatile unsigned char *)0xD40E;
    volatile unsigned char *colpf0 = (volatile unsigned char *)0xD016;
    volatile unsigned char *colpf1 = (volatile unsigned char *)0xD017;
    volatile unsigned char *colpf2 = (volatile unsigned char *)0xD018;
    volatile unsigned char *colbk  = (volatile unsigned char *)0xD01A;

    /* Display list: 24 blank lines, 24 Mode 8 rows (the first one loads the
     * screen address), then jump back to the top and wait for vblank. */
    int i = 0;
    while (i < 3) {
        dl[i] = 0x70; /* 8 blank scanlines */
        i = i + 1;
    }
    dl[3] = 0x48; /* Mode 8 + LMS */
    dl[4] = 0x00;
    dl[5] = 0x52; /* screen at $5200 */
    i = 6;
    while (i < 6 + 23) {
        dl[i] = 0x08; /* Mode 8 */
        i = i + 1;
    }
    dl[i] = 0x41; /* JVB: jump to the display list and wait for vblank */
    dl[i + 1] = 0x00;
    dl[i + 2] = 0x50;

    /* Background black, all playfield colours white (Mode 8 picks COLPF1). */
    *colbk = 0x00;
    *colpf0 = 0x0E;
    *colpf1 = 0x0E;
    *colpf2 = 0x0E;

    /* Point ANTIC at our display list and enable narrow/normal playfield DMA. */
    *dmactl = 0x00;
    *sdlstl = 0x00;
    *sdlsth = 0x50;
    *dmactl = 0x22;
    /* Stop the OS vblank handler so it cannot touch colours or the list. */
    *nmien = 0x00;

    int y = 0;
    while (y < 192) {
        int cy = -60 + ((y * 5) >> 3);
        int row = y >> 3;
        int line = y & 7;
        int row_base = row * 320 + line * 40;
        int bx = 0;
        while (bx < 40) {
            int byte_val = 0;
            int bit = 0;
            int mask = 128;
            while (bit < 8) {
                int x = (bx << 3) + bit;
                int cx = -150 + ((x * 5) >> 3);
                int it = mandel_iter(cx, cy);
                if (it == MAX_ITER || ((it >> 1) & 1) == 0) {
                    byte_val = byte_val | mask;
                }
                mask = mask >> 1;
                bit = bit + 1;
            }
            screen[row_base + bx] = (unsigned char)byte_val;
            bx = bx + 1;
        }
        y = y + 1;
    }

    while (1) {}
    return 0;
}
