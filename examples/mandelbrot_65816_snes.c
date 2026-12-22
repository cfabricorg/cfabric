/* ============================================================================
 * SNES (65816) 4bpp Mandelbrot, BG1 256x224, 896 unique tiles
 *   - VRAM $0000: tile data (896 tiles x 32 bytes, 4bpp planar)
 *   - VRAM $E000: BG1 tilemap (32x28 entries)
 *   - CGRAM $0000: BG1 palette 0 (black, grey, light grey, white)
 *   ./cfabric --arch=65816 -o mandel_snes.sfc examples/mandelbrot_65816_snes.c
 * ============================================================================ */

#define MAX_ITER 24

int main(void) {
    volatile unsigned char *inidisp = (volatile unsigned char *)0x2100;
    volatile unsigned char *bgmode  = (volatile unsigned char *)0x2105;
    volatile unsigned char *bg1sc   = (volatile unsigned char *)0x2107;
    volatile unsigned char *bg12nba = (volatile unsigned char *)0x210B;
    volatile unsigned char *tm      = (volatile unsigned char *)0x212C;
    volatile unsigned char *vmain   = (volatile unsigned char *)0x2115;
    volatile unsigned char *vmaddl  = (volatile unsigned char *)0x2116;
    volatile unsigned char *vmaddh  = (volatile unsigned char *)0x2117;
    volatile unsigned int  *vmdat   = (volatile unsigned int  *)0x2118;
    volatile unsigned char *cgadd   = (volatile unsigned char *)0x2121;
    volatile unsigned char *cgdata  = (volatile unsigned char *)0x2122;

    *inidisp = 0x80;  /* forced blank while the PPU is programmed */
    *bgmode = 0x01;   /* mode 1: BG1 4bpp */
    *bg1sc = 0xE0;    /* BG1 tilemap at $E000, 32x32 */
    *bg12nba = 0x00;  /* BG1 tile data at $0000 */
    *tm = 0x01;       /* main screen: BG1 */
    *vmain = 0x80;    /* VRAM increment after the high byte */

    /* BG1 palette 0: black, grey, light grey, white (BGR555). */
    *cgadd = 0x00;
    *cgdata = 0x00; *cgdata = 0x00;
    *cgdata = 0x08; *cgdata = 0x21;
    *cgdata = 0x10; *cgdata = 0x42;
    *cgdata = 0xFF; *cgdata = 0x7F;

    /* Render 32x28 tiles; each row is two VRAM words: planes 0/1 then 2/3. */
    int tid = 0;
    int ty = 0;
    while (ty < 28) {
        int tx = 0;
        while (tx < 32) {
            int taddr = tid << 4;
            *vmaddl = (unsigned char)(taddr & 255);
            *vmaddh = (unsigned char)(taddr >> 8);
            int py = 0;
            while (py < 8) {
                int cy = -84 + (((ty << 3) + py) * 3 >> 2);
                int p01 = 0;
                int px = 0;
                while (px < 8) {
                    int cx = -141 + (((tx << 3) + px) * 3 >> 2);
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
                    int shade = 3;
                    if (iter < MAX_ITER) shade = (iter >> 1) & 3;
                    int bit = 1 << (7 - px);
                    if (shade & 1) p01 = p01 | bit;
                    if (shade & 2) p01 = p01 | (bit << 8);
                    px = px + 1;
                }
                *vmdat = (unsigned int)p01;  /* planes 0/1 */
                *vmdat = 0;                 /* planes 2/3: colours 0-3 only */
                py = py + 1;
            }
            tid = tid + 1;
            tx = tx + 1;
        }
        ty = ty + 1;
    }

    /* Tilemap: 32x28 entries, palette 0, no flips. */
    int row = 0;
    while (row < 28) {
        int naddr = 0x7000 + row * 32;
        *vmaddl = (unsigned char)(naddr & 255);
        *vmaddh = (unsigned char)(naddr >> 8);
        int col = 0;
        while (col < 32) {
            *vmdat = (unsigned int)(row * 32 + col);
            col = col + 1;
        }
        row = row + 1;
    }

    *inidisp = 0x0F; /* full brightness */
    while (1) {}
    return 0;
}
