/* ============================================================================
 * Amstrad CPC 464/664 Mode 1 (320x200, 4 colours) Mandelbrot
 *
 * Screen RAM is 16 KB at 0xC000 (visible once the upper ROM is disabled):
 *   addr = 0xC000 + (y / 8) * 80 + (y % 8) * 0x800 + byte_in_line
 *
 * Mode 1 packs four 2-bit pixels per byte:
 *   pixel p (0..3): colour bit 0 -> bit (7 - p), colour bit 1 -> bit (3 - p)
 *
 *   ./cfabric --cpc -o mandel_cpc.dsk examples/mandelbrot_cpc.c
 *   ./cfabric --cpc -o mandel_cpc.sna examples/mandelbrot_cpc.c
 * ============================================================================ */

void outp(int port, int val);

#define SCREEN ((volatile unsigned char *)0xC000)

/* Gate Array hardware colour numbers (5-bit CPC palette). */
#define BLACK   20
#define WHITE   11
#define RED     12
#define YELLOW  10

#define MAX_ITER 16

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

static void set_ink(int pen, int colour) {
    outp(0x7F00, pen);          /* select pen */
    outp(0x7F00, 0x40 | colour); /* set its colour */
}

int main(void) {
    /* Gate Array: Mode 1, upper ROM disabled, lower ROM enabled. */
    outp(0x7F00, 0x89);

    set_ink(0, BLACK);
    set_ink(1, WHITE);
    set_ink(2, RED);
    set_ink(3, YELLOW);
    set_ink(16, BLACK); /* border */

    int y = 0;
    while (y < 100) {
        int line = (y >> 3) * 80 + (y & 7) * 0x800;
        int cy = -62 + ((y * 5) >> 3);
        int bx = 0;
        while (bx < 80) {
            int val = 0;
            int p = 0;
            while (p < 4) {
                int x = (bx << 2) + p;
                int cx = -132 + ((x * 5) >> 3);
                int it = mandel_iter(cx, cy);
                int col = (it >= MAX_ITER) ? 0 : 1 + (it % 3);
                if (col & 1) val = val | (0x80 >> p);
                if (col & 2) val = val | (0x08 >> p);
                p = p + 1;
            }
            SCREEN[line + bx] = (unsigned char)val;
            bx = bx + 1;
        }

        /* The set is symmetric about the real axis: copy the line to its mirror. */
        int my = 199 - y;
        int mline = (my >> 3) * 80 + (my & 7) * 0x800;
        bx = 0;
        while (bx < 80) {
            SCREEN[mline + bx] = SCREEN[line + bx];
            bx = bx + 1;
        }
        y = y + 1;
    }
    return 0;
}
