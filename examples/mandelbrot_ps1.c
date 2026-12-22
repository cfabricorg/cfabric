/* ============================================================================
 * PlayStation 1 (MIPS R3000A) Mandelbrot - 320x240, 15-bit GPU framebuffer
 *
 * Build:  ./cfabric --arch=ps1 -o build/ps1/mandel.exe examples/mandelbrot_ps1.c
 * Run:    pcsx-redux -exe build/ps1/mandel.exe
 *
 * The PS1 CPU has no FPU, so the iteration is Q4.12 fixed point (1.0 = 4096):
 * |z| stays small enough that z*z fits in a signed 32-bit int.  Each scanline
 * is computed on the CPU, uploaded to VRAM with a GP0(A0h) CPU-to-VRAM
 * transfer, and the GPU displays VRAM as a 320x240 NTSC image.  Progress dots
 * go to the PCSX-Redux debug API (0x1F802080), which is harmless on hardware.
 * ============================================================================ */

static volatile unsigned int *gp0 = (volatile unsigned int *)0x1F801810u;
static volatile unsigned int *gp1 = (volatile unsigned int *)0x1F801814u;

int putchar(int c);

#define WIDTH    320
#define HEIGHT   240
#define FIX      12
#define ONE      (1 << FIX)
#define MAX_ITER 64

static unsigned short line[WIDTH];
static unsigned short palette[MAX_ITER];

static void gpu_init(void) {
    *gp1 = 0x00000000u;   /* reset GPU */
    *gp1 = 0x01000000u;   /* reset the command buffer */
    *gp1 = 0x02000000u;   /* acknowledge IRQ */
    *gp1 = 0x03000001u;   /* display off (bit 0: 1 = off) */
    *gp1 = 0x04000000u;   /* DMA off */
    *gp1 = 0x05000000u;   /* display area start (0,0) */
    *gp1 = 0x06C60260u;   /* horizontal range: NTSC 320 */
    *gp1 = 0x07040010u;   /* vertical range: NTSC 240 */
    *gp1 = 0x08000001u;   /* 320x240 NTSC, 15-bit colour */

    /* Clear all of VRAM with a fill rectangle (size 0 means 1024x512). */
    *gp0 = 0x02000000u;
    *gp0 = 0x00000000u;
    *gp0 = 0x00000000u;

    *gp1 = 0x03000000u;   /* display on: rows appear as they are rendered */
}

/* 15-bit direct colour: 0bbbbbgggggrrrrr */
static unsigned short rgb15(int r, int g, int b) {
    return (unsigned short)(r | (g << 5) | (b << 10));
}

static void make_palette(void) {
    int i;
    for (i = 0; i < MAX_ITER; i++) {
        int r = (i * 4) & 31;
        int g = (i * 7) & 31;
        int b = (i * 10) & 31;
        palette[i] = rgb15(r, g, b);
    }
}

/* Upload one scanline of WIDTH 15-bit pixels at VRAM (0, y). */
static void upload_line(int y) {
    int i;
    *gp0 = 0xA0000000u;                     /* CPU to VRAM */
    *gp0 = (unsigned int)(y << 16);         /* destination x=0, y */
    *gp0 = (unsigned int)((1 << 16) | WIDTH); /* width x height */
    for (i = 0; i < WIDTH; i += 2)
        *gp0 = (unsigned int)line[i] | ((unsigned int)line[i + 1] << 16);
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

    gpu_init();
    make_palette();

    int step = (3 * ONE) / WIDTH;          /* 3.0 across 320 pixels ~ 0.0094 */
    int cx0 = -(2200 * ONE) / 1000;        /* -2.2 */
    int cy0 = -(1125 * ONE) / 1000;        /* -1.125, same scale as cx */

    for (y = 0; y < HEIGHT; y++) {
        int cy = cy0 + y * step;
        for (x = 0; x < WIDTH; x++) {
            int it = mandel(cx0 + x * step, cy);
            line[x] = (it >= MAX_ITER) ? 0 : palette[it];
        }
        upload_line(y);
        if ((y & 15) == 15) { putchar('.'); putchar(10); }
    }
    return 0;
}
