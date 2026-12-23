/* ============================================================================
 * Sega Saturn (SH-2) Mandelbrot - 320x224 NBG0 256-colour bitmap
 *
 * Build:  ./cfabric --arch=saturn -o build/saturn/mandel.ss examples/mandelbrot_saturn.c
 * Run:    load build/saturn/mandel.ss in Mednafen (or another Saturn emulator
 *         that accepts a bootable ROM cartridge)
 *
 * The SH-2 has a 32-bit hardware multiplier but no FPU, so the iteration is
 * Q4.12 fixed point (like the PS1, N64 and Genesis examples).  VDP2's NBG0 is
 * used as a 512x256 8-bit bitmap: each dot is a CRAM palette index, so the
 * Mandelbrot writes one byte per pixel and the VDP keeps scanning it out.
 * ============================================================================ */

typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned int   u32;

#define VDP2_REG ((volatile u16 *)0x05F80000u)
#define VDP2_VRAM ((volatile u8 *)0x05E00000u)
#define VDP2_CRAM ((volatile u16 *)0x05F00000u)

/* NBG0 bitmap is 512 dots wide; only the left 320 are visible. */
#define BMP_STRIDE 512
#define WIDTH      320
#define HEIGHT     224
#define FIX        12
#define ONE        (1 << FIX)
#define MAX_ITER   24

/* VDP2 register offsets (word index into the register file). */
#define R_TVMD      0x00
#define R_RAMCTL    0x0E
#define R_CYCA0L    0x10
#define R_CYCA0U    0x12
#define R_CYCA1L    0x14
#define R_CYCA1U    0x16
#define R_CYCB0L    0x18
#define R_CYCB0U    0x1A
#define R_CYCB1L    0x1C
#define R_CYCB1U    0x1E
#define R_BGON      0x20
#define R_CHCTLA    0x28
#define R_BMPNA     0x2C
#define R_PNCN0     0x30
#define R_MPABN0    0x40
#define R_ZMXIN0    0x78
#define R_ZMYIN0    0x7C
#define R_PRINA     0xF8

static void reg(int off, u16 v) {
    VDP2_REG[off] = v;
}

/* Saturn colour: 0bBBBBBGGGGGRRRRR (bit 15 = MSB shadow/transparent). */
static u16 color(int i) {
    int r = 0, g = 0, b = 0;
    if (i <= 0) return 0;
    if (i <= 5) b = i + 2;                            /* blue ramp */
    else if (i <= 9) { b = 7; g = (i - 5) * 2 - 1; }  /* cyan */
    else if (i <= 12) { g = 7; r = (i - 9) * 2; }     /* yellow to red */
    else { r = 7; g = 15 - i; b = i - 12; }           /* red to magenta */
    return (u16)(((b & 31) << 10) | ((g & 31) << 5) | (r & 31));
}

static void vdp2_init(void) {
    reg(R_TVMD, 0x8000);      /* display off while the bitmap is filled */
    reg(R_RAMCTL, 0x0200);
    /* VRAM cycle patterns: CPU access to VRAM-A, NBG0 reads from VRAM-B,
     * following the VDP2 manual's full-screen NBG0 bitmap example. */
    reg(R_CYCA0L, 0x4444);
    reg(R_CYCA0U, 0x4444);
    reg(R_CYCA1L, 0xFFFF);
    reg(R_CYCA1U, 0xFFFF);
    reg(R_CYCB0L, 0x4444);
    reg(R_CYCB0U, 0x4444);
    reg(R_CYCB1L, 0xCFFF);
    reg(R_CYCB1U, 0xFFFF);
    reg(R_BGON, 0x0001);      /* NBG0 on */
    reg(R_CHCTLA, 0x0012);    /* NBG0: 256 colours, bitmap, 512x256 */
    reg(R_BMPNA, 0x0000);     /* palette number 0 */
    reg(R_PNCN0, 0x0000);
    reg(R_MPABN0, 0x0000);    /* bitmap base = VRAM 0 */
    reg(R_ZMXIN0, 0x0001);    /* coordinate increment 1.0 */
    reg(R_ZMYIN0, 0x0001);
    reg(R_PRINA, 0x0007);     /* NBG0 priority 7 */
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
    int x, y;
    int step = (3 * ONE) / WIDTH;          /* 3.0 across 320 pixels */
    int cx0 = -(2200 * ONE) / 1000;        /* -2.2 */
    int cy0 = -(1125 * ONE) / 1000;        /* -1.125 */

    vdp2_init();

    for (x = 0; x < 16; x++) VDP2_CRAM[x] = color(x);

    for (y = 0; y < HEIGHT; y++) {
        int cy = cy0 + y * step;
        for (x = 0; x < WIDTH; x++) {
            int it = mandel(cx0 + x * step, cy);
            VDP2_VRAM[y * BMP_STRIDE + x] = (u8)((it >= MAX_ITER) ? 0 : 1 + (it % 15));
        }
    }

    reg(R_TVMD, 0x8001);       /* display on, 320x224 */
    for (;;) { }
}
