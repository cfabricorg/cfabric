/* ============================================================================
 * NES (Ricoh 2A03) 4-Shade Mandelbrot (144x112, 252 tiles)
 *   - Pattern table 0 (CHR-RAM, $0000-$0FFF): one unique tile per 8x8 block
 *   - Nametable 0 ($2000): border tile 255 around an 18x14 tile field
 *   - Palette 0 ($3F00): black, grey, light grey, white
 *   ./cfabric --arch=6502 -o mandel_nes.nes examples/mandelbrot_6502_nes.c
 * ============================================================================ */

#define MAX_ITER 24

int main(void) {
    volatile unsigned char *ppuctrl = (volatile unsigned char *)0x2000;
    volatile unsigned char *ppumask = (volatile unsigned char *)0x2001;
    volatile unsigned char *ppustat = (volatile unsigned char *)0x2002;
    volatile unsigned char *ppuaddr = (volatile unsigned char *)0x2006;
    volatile unsigned char *ppudata = (volatile unsigned char *)0x2007;

    /* Wait for the PPU to warm up (two vblanks), keep rendering off. */
    while ((*ppustat & 0x80) == 0) {}
    while ((*ppustat & 0x80) == 0) {}
    *ppuctrl = 0x00;
    *ppumask = 0x00;

    /* Background palette 0: black, grey, light grey, white. */
    *ppuaddr = 0x3F;
    *ppuaddr = 0x00;
    *ppudata = 0x0F;
    *ppudata = 0x00;
    *ppudata = 0x10;
    *ppudata = 0x30;

    /* Nametable: every cell is the border tile, then clear the attributes. */
    *ppuaddr = 0x20;
    *ppuaddr = 0x00;
    int i = 0;
    while (i < 960) {
        *ppudata = 255;
        i = i + 1;
    }
    i = 0;
    while (i < 64) {
        *ppudata = 0;
        i = i + 1;
    }

    /* Tile 255 is the border: colour 0 everywhere. */
    *ppuaddr = 0x0F;
    *ppuaddr = 0xF0;
    i = 0;
    while (i < 16) {
        *ppudata = 0;
        i = i + 1;
    }

    /* Render 144x112 Mandelbrot into tiles 0..251 (Q6 fixed point, 2x2 Bayer
     * dither).  Each tile is 8 bytes of plane 0 then 8 bytes of plane 1. */
    int ty = 0;
    int tid = 0;
    while (ty < 14) {
        int tx = 0;
        while (tx < 18) {
            unsigned char hi_buf[8];
            int taddr = tid << 4;
            *ppuaddr = (unsigned char)(taddr >> 8);
            *ppuaddr = (unsigned char)(taddr & 255);
            int py = 0;
            while (py < 8) {
                int cy = -70 + (((ty * 8 + py) * 5) >> 2);
                unsigned char lo = 0;
                unsigned char hi = 0;
                int px = 0;
                while (px < 8) {
                    int cx = -134 + (((tx * 8 + px) * 5) >> 2);
                    int zx = 0;
                    int zy = 0;
                    int iter = 0;
                    while (iter < MAX_ITER) {
                        if (zx > 127 || zx < -127 || zy > 127 || zy < -127) break;
                        int zx2 = (zx * zx) >> 6;
                        int zy2 = (zy * zy) >> 6;
                        if (zx2 + zy2 > 256) break;
                        int nzx = zx2 - zy2 + cx;
                        zy = ((zx * zy) >> 5) + cy;
                        zx = nzx;
                        iter = iter + 1;
                    }
                    /* Contour bands: two iterations per shade, interior solid */
                    unsigned char shade = 3;
                    if (iter < MAX_ITER) shade = (unsigned char)((iter >> 1) & 3);
                    unsigned char bit = (unsigned char)(1 << (7 - px));
                    if (shade & 1) lo = lo | bit;
                    if (shade & 2) hi = hi | bit;
                    px = px + 1;
                }
                *ppudata = lo;
                hi_buf[py] = hi;
                py = py + 1;
            }
            py = 0;
            while (py < 8) {
                *ppudata = hi_buf[py];
                py = py + 1;
            }
            tid = tid + 1;
            tx = tx + 1;
        }
        ty = ty + 1;
    }

    /* Place the 18x14 tile field in the middle of the nametable. */
    int row = 0;
    while (row < 14) {
        int naddr = 0x2000 + (row + 8) * 32 + 7;
        *ppuaddr = (unsigned char)(naddr >> 8);
        *ppuaddr = (unsigned char)(naddr & 255);
        int col = 0;
        while (col < 18) {
            *ppudata = (unsigned char)(row * 18 + col);
            col = col + 1;
        }
        row = row + 1;
    }

    /* Enable the background (pattern table 0, nametable 0) and show it. */
    *ppuctrl = 0x00;
    *ppumask = 0x0A;
    while (1) {}
    return 0;
}
