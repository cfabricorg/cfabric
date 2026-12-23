/* ============================================================================
 * Nintendo 64 (MIPS R4300i) Mandelbrot - 320x240, 16-bit VI framebuffer
 *
 * Build:  ./cfabric --arch=n64 --n64-ipl3=<ipl3.z64> \
 *             -o build/n64/mandel.z64 examples/mandelbrot_n64.c
 * Run:    load build/n64/mandel.z64 in an N64 emulator
 *
 * The ROM is libdragon's open-source IPL3 bootcode followed by a small ELF32
 * that IPL3 loads at 0x80000400.  The Mandelbrot iteration is Q4.12 fixed
 * point (the R4300i has an FPU, but the other retro examples are fixed point
 * too and this keeps the inner loop cheap).
 *
 * The framebuffer lives at RDRAM 0x00200000 and is written through its
 * uncached KSEG1 alias (0xA0200000): the VI scans RDRAM out directly and does
 * not snoop the CPU's data cache.  The VI is programmed for NTSC 320x240,
 * 16-bit RGBA5551.
 * ============================================================================ */

#define FB_PHYS  0x00200000u
#define FB_CPU   0xA0200000u

static volatile unsigned int *vi = (volatile unsigned int *)0xA4400000u;
static unsigned short *fb = (unsigned short *)FB_CPU;

#define WIDTH    320
#define HEIGHT   240
#define FIX      12
#define ONE      (1 << FIX)
#define MAX_ITER 64

static unsigned short palette[MAX_ITER];

/* VI registers are indexed from 0xA4400000 (see vi.h). */
static void vi_init(void) {
    vi[0]  = 0x00000000u;   /* blank while configuring */
    vi[1]  = FB_PHYS;      /* VI_ORIGIN: framebuffer physical address */
    vi[2]  = WIDTH;        /* VI_WIDTH: pixels per row */
    vi[3]  = 2;            /* VI_V_INTR (unused: no interrupts enabled) */
    vi[5]  = 0x03E52239u;   /* VI_BURST */
    vi[6]  = 0x0000020Du;   /* VI_V_SYNC: 525 half-lines (NTSC) */
    vi[7]  = 0x00000C15u;   /* VI_H_SYNC: h total */
    vi[8]  = 0x0C150C15u;   /* VI_H_SYNC_LEAP */
    vi[9]  = 0x006C02ECu;   /* VI_H_START: x0=108, x1=748 */
    vi[10] = 0x00230203u;   /* VI_V_START: y0=35, y1=515 */
    vi[11] = 0x000E0204u;   /* VI_V_BURST */
    vi[12] = 0x00000200u;   /* VI_X_SCALE: 320 px across 640 output */
    vi[13] = 0x00000400u;   /* VI_Y_SCALE: 240 lines across 480 */
    vi[0]  = 0x00003202u;   /* VI_CTRL: 16-bit, AA resample, pixel advance 3 */
}

/* RGBA5551: rrrrr ggggg bbbbb a */
static unsigned short rgba5551(int r, int g, int b) {
    return (unsigned short)((r << 11) | (g << 6) | (b << 1) | 1);
}

static void make_palette(void) {
    int i;
    for (i = 0; i < MAX_ITER; i++)
        palette[i] = rgba5551((i * 4) & 31, (i * 7) & 31, (i * 10) & 31);
}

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
    int x, y;

    make_palette();

    /* Clear the framebuffer before enabling the display. */
    for (y = 0; y < HEIGHT; y++)
        for (x = 0; x < WIDTH; x++)
            fb[y * WIDTH + x] = 0;

    vi_init();

    int step = (3 * ONE) / WIDTH;          /* 3.0 across 320 pixels */
    int cx0 = -(2200 * ONE) / 1000;        /* -2.2 */
    int cy0 = -(1125 * ONE) / 1000;        /* -1.125, same scale as cx */

    for (y = 0; y < HEIGHT; y++) {
        int cy = cy0 + y * step;
        for (x = 0; x < WIDTH; x++) {
            int it = mandel(cx0 + x * step, cy);
            fb[y * WIDTH + x] = (it >= MAX_ITER) ? 0 : palette[it];
        }
    }
    return 0;
}
