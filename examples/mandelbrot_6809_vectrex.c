/* ============================================================================
 * Mandelbrot set on the Vectrex (Motorola 6809, vector display)
 *
 * The Vectrex has no framebuffer: the BIOS draws vectors, and the picture is
 * redrawn every refresh.  Evaluating the Mandelbrot set is far too slow to do
 * per frame on a 1.5 MHz 6809, so:
 *
 *   1. compute the set once, keeping the left/right envelope of each row,
 *   2. record the two envelope contours as a vector command list,
 *   3. every frame just replay the list through Moveto_d / Draw_Line_d.
 *
 * Only the outer points are joined: each row contributes its leftmost and
 * rightmost in-set cell, and consecutive rows are connected into a staircase
 * contour.  That is both the classic vector-display way to show the set and
 * far less beam travel than filling the interior.
 *
 * Coordinates are Q10.6 fixed point (64 == 1.0).  The Vectrex beam range is
 * about -128..127 in each axis, so the grid spans -104..104 and the complex
 * window is roughly -1.6..1.6 in both directions.
 *
 * Build:  ./cfabric --arch=6809 -o mandel.vec examples/mandelbrot_6809_vectrex.c
 * ============================================================================ */

void Wait_Recal(void);
void Intensity_a(int i);
void Moveto_d(int y, int x);
void Draw_Line_d(int y, int x);
void Reset0Ref(void);

#define MAX_ITER 14
#define ROWS 27
#define COLS 27
#define STEP 8
#define VMAX 200

/* Per-row envelope of the set (signed 8-bit beam coordinates).  A row is
 * empty when lo > hi.  Zero-initialized by the startup stub. */
static signed char lo[ROWS];
static signed char hi[ROWS];

/* Vector command list: each command is a signed (dy, dx) pair; the draw bit
 * for command k lives in vdraw[k >> 3].  (127, 127) means "recenter". */
static signed char    vbuf[VMAX * 2];
static unsigned char  vdraw[(VMAX + 7) / 8];
static int            vcount;

/* Return 1 when (cr, ci) is in the set. */
static int mandel(int cr, int ci) {
    int zr = 0;
    int zi = 0;
    int n;
    for (n = 0; n < MAX_ITER; n++) {
        int zr2, zi2;
        /* Keep |z| bounded before squaring: 16-bit products must not wrap. */
        if (zr > 128 || zr < -128 || zi > 128 || zi < -128) return 0;
        zr2 = (zr * zr) >> 6;
        zi2 = (zi * zi) >> 6;
        if (zr2 + zi2 > 256) return 0;      /* |z|^2 > 4.0 */
        zi = 2 * ((zr * zi) >> 6) + ci;
        zr = zr2 - zi2 + cr;
    }
    return 1;
}

static void vadd(int draw, int dy, int dx) {
    if (vcount >= VMAX) return;
    vbuf[vcount * 2] = (signed char)dy;
    vbuf[vcount * 2 + 1] = (signed char)dx;
    if (draw) vdraw[vcount >> 3] |= (unsigned char)(1 << (vcount & 7));
    vcount++;
}

static void vreset(void) { vadd(0, 127, 127); }

/* Draw a horizontal step, split at the BIOS's 8-bit delta limit. */
static void vh(int dx) {
    while (dx > 100)  { vadd(1, 0, 100);  dx -= 100; }
    while (dx < -100) { vadd(1, 0, -100); dx += 100; }
    if (dx) vadd(1, 0, dx);
}

int main(void) {
    int row, col, k, side;

    /* 1. Evaluate the set once and keep each row's envelope. */
    for (row = 0; row < ROWS; row++) {
        lo[row] = 127;
        hi[row] = -128;
        int ci = -104 + row * STEP;
        for (col = 0; col < COLS; col++) {
            int cr = -128 + col * STEP;   /* complex coordinate */
            int sx = -104 + col * STEP;   /* beam coordinate */
            if (mandel(cr, ci)) {
                if (sx < lo[row]) lo[row] = (signed char)sx;
                if (sx > hi[row]) hi[row] = (signed char)sx;
            }
        }
    }

    /* 2. Record the left and right contours as connected staircases.  The
     * two sides are written out separately: one shared body with a
     * `side ? hi : lo` select is harder to keep track of. */
    {
        int started = 0;
        int px = 0, py = 0;
        for (row = 0; row < ROWS; row++) {
            int x, y;
            if (lo[row] > hi[row]) continue;
            x = lo[row];
            y = -104 + row * STEP;
            if (!started) { vreset(); vadd(0, y, x); started = 1; }
            else          { vh(x - px); vadd(1, y - py, 0); }
            px = x;
            py = y;
        }
    }
    {
        int started = 0;
        int px = 0, py = 0;
        for (row = 0; row < ROWS; row++) {
            int x, y;
            if (lo[row] > hi[row]) continue;
            x = hi[row];
            y = -104 + row * STEP;
            if (!started) { vreset(); vadd(0, y, x); started = 1; }
            else          { vh(x - px); vadd(1, y - py, 0); }
            px = x;
            py = y;
        }
    }

    /* 3. Replay forever. */
    for (;;) {
        Wait_Recal();
        Intensity_a(0x30);
        for (k = 0; k < vcount; k++) {
            int dy = vbuf[k * 2];
            int dx = vbuf[k * 2 + 1];
            if (dy == 127 && dx == 127)              Reset0Ref();
            else if (vdraw[k >> 3] & (1 << (k & 7))) Draw_Line_d(dy, dx);
            else                                    Moveto_d(dy, dx);
        }
    }
    return 0;
}
