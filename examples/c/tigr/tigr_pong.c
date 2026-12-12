/* Auto-playing PONG cart for the CFabric x tigr hosts.
 *
 * Two AI paddles rally forever; the score is drawn with 3x5 rect "digits"
 * because tigrPrint() needs variadic function definitions (not supported yet).
 * Everything is integer and deterministic: the same number of frame() calls
 * always produces the same picture, so the hosts' framebuffer hashes match.
 *
 * Select it with:  ./tigr_cocoa --cart tigr_pong.c
 *                  ./tigr_sdl   --cart tigr_pong.c
 * or:              make demo-tigr-pong
 */
#include "tigr.h"
#include "tigr_bitmaps.c"
#include "tigr_utils.c"

#define W 320
#define H 240

#define PW 6      /* paddle width  */
#define PH 40     /* paddle height */
#define BR 3      /* ball half-size */
#define PLX 10    /* left paddle x  */
#define PRX (W - PLX - PW)

static Tigr *g_screen;

/* game state */
static int bx, by, bvx, bvy;
static int p1y, p2y;
static int s1, s2;
static int frame_no;
static int wob1, wob2;   /* AI aiming error, fixed for the whole rally */

/* 3x5 glyph rows, flattened: CFabric can declare and initialise a 2-D array
 * (row-major, verified against clang) but `digit_rows[d][row]` indexing is not
 * supported yet, so index it by hand. */
static const unsigned char digit_rows[50] = {
    7, 5, 5, 5, 7,   2, 6, 2, 2, 7,   7, 1, 7, 4, 7,   7, 1, 7, 1, 7,
    5, 5, 7, 1, 1,   7, 4, 7, 1, 7,   7, 4, 7, 5, 7,   7, 1, 1, 1, 1,
    7, 5, 7, 5, 7,   7, 5, 7, 1, 7
};

static void draw_digit(int x, int y, int d, int scale, TPixel c) {
    if (d < 0 || d > 9) return;
    for (int row = 0; row < 5; row++) {
        unsigned bits = digit_rows[d * 5 + row];
        for (int col = 0; col < 3; col++) {
            if (bits & (4u >> col))
                tigrFill(g_screen, x + col * scale, y + row * scale, scale, scale, c);
        }
    }
}

/* Draws `v` left-aligned at x. (Digits used to be placed at fixed offsets 0, 4s
 * and 8s inside a 3-digit field, which silently pushed a 1-digit score 8*scale
 * pixels to the right — that put both scores on the right half.) */
static void draw_number(int x, int y, int v, int scale, TPixel c) {
    if (v >= 100) { draw_digit(x, y, v / 100, scale, c); x += 4 * scale; v %= 100; }
    if (v >= 10)  { draw_digit(x, y, v / 10, scale, c);  x += 4 * scale; v %= 10; }
    draw_digit(x, y, v, scale, c);
}

/* Width of draw_number()'s output for `v` at `scale` (3 tall cells + 1 gap). */
static int number_width(int v, int scale) {
    int digits = (v >= 100) ? 3 : (v >= 10 ? 2 : 1);
    return ((digits - 1) * 4 + 3) * scale;
}

/* Draw `v` so that its right edge lands on `x_right`. */
static void draw_number_right(int x_right, int y, int v, int scale, TPixel c) {
    draw_number(x_right - number_width(v, scale), y, v, scale, c);
}

static void serve(int dir) {
    bx = W / 2;
    by = H / 2;
    bvx = 2 * dir;
    bvy = (frame_no & 2) ? 1 : -1;
    /* New rally, new (fixed) aiming error for each paddle. Re-rolling this every
     * frame is what made the paddles buzz around the predicted intercept. */
    wob1 = ((frame_no * 7) % 19) - 9;
    wob2 = ((frame_no * 5) % 13) - 6;
}

static void reset(void) {
    p1y = p2y = H / 2 - PH / 2;
    s1 = s2 = 0;
    frame_no = 0;
    serve(1);
}

/* Where will the ball cross `target_x`? Mirror the real physics (wall bounces),
 * which makes the AI look competent without any floating point. */
static int predict_y(int target_x, int wobble) {
    int x = bx, y = by, vx = bvx, vy = bvy;
    int guard = 0;
    while (guard++ < 2000) {
        if (vx > 0 ? (x >= target_x) : (x <= target_x)) break;
        x += vx;
        y += vy;
        if (y < BR)          { y = BR + (BR - y);           vy = -vy; }
        if (y > H - 1 - BR)  { y = (H - 1 - BR) * 2 - y;    vy = -vy; }
    }
    return y + wobble;
}

/* Move the paddle towards `target` without overshooting: full speed while far
 * away, the exact remaining distance when close. A fixed ±deadzone stop band
 * plus a constant target is what removes the per-frame oscillation. */
static void ai_paddle(int *py, int target, int speed) {
    int center = *py + PH / 2;
    int diff = target - center;
    int dz = 2;
    if (diff > dz) {
        int step = diff - dz;
        *py += (step < speed) ? step : speed;
    } else if (diff < -dz) {
        int step = -diff - dz;
        *py -= (step < speed) ? step : speed;
    }
    if (*py < 0) *py = 0;
    if (*py > H - PH) *py = H - PH;
}

static void step(void) {
    frame_no++;

    /* paddle AI: track the incoming ball, otherwise ease back to the middle.
     * Left reacts slower than right, so the rally eventually breaks. */
    int t1 = (bvx < 0) ? predict_y(PLX + PW + BR, wob1) : H / 2;
    int t2 = (bvx > 0) ? predict_y(PRX - BR, wob2) : H / 2;
    ai_paddle(&p1y, t1, 3);
    ai_paddle(&p2y, t2, 4);

    /* ball */
    bx += bvx;
    by += bvy;
    if (by < BR)          { by = BR + (BR - by);           bvy = -bvy; }
    if (by > H - 1 - BR)  { by = (H - 1 - BR) * 2 - by;    bvy = -bvy; }

    /* left paddle */
    if (bvx < 0 && bx - BR <= PLX + PW && bx - BR >= PLX - BR &&
        by + BR >= p1y && by - BR <= p1y + PH) {
        bx = PLX + PW + BR;
        bvx = -bvx;
        bvy += (by - (p1y + PH / 2)) / 6;
        if (bvy > 4) bvy = 4;
        if (bvy < -4) bvy = -4;
    }
    /* right paddle */
    if (bvx > 0 && bx + BR >= PRX && bx + BR <= PRX + PW + BR &&
        by + BR >= p2y && by - BR <= p2y + PH) {
        bx = PRX - BR;
        bvx = -bvx;
        bvy += (by - (p2y + PH / 2)) / 6;
        if (bvy > 4) bvy = 4;
        if (bvy < -4) bvy = -4;
    }

    /* scoring */
    if (bx < -BR)      { s2++; serve(1); }
    if (bx > W + BR)   { s1++; serve(-1); }

    /* keep the rally from getting too fast */
    if (bvx > 5) bvx = 5;
    if (bvx < -5) bvx = -5;
}

Tigr *frame(unsigned tick) {
    if (!g_screen) g_screen = tigrBitmap(W, H);
    if (tick == 0) reset();
    step();

    /* court. NB: tigrFillRect() insets by 1px on every side (it fills inside a
     * 1px border), so thin shapes must use tigrFill() instead. */
    tigrClear(g_screen, tigrRGB(0x10, 0x14, 0x1c));
    for (int y = 0; y < H; y += 14)
        tigrFill(g_screen, W / 2 - 1, y, 2, 7, tigrRGB(50, 60, 78));
    tigrRect(g_screen, 0, 0, W, H, tigrRGB(60, 72, 92));

    /* paddles + ball */
    tigrFill(g_screen, PLX, p1y, PW, PH, tigrRGB(230, 230, 240));
    tigrFill(g_screen, PRX, p2y, PW, PH, tigrRGB(230, 230, 240));
    tigrFillCircle(g_screen, bx, by, BR, tigrRGB(255, 220, 70));

    /* score: right-aligned 10px left of the centre line, left-aligned 10px
     * right of it, so the dashes always sit between the two numbers */
    draw_number_right(W / 2 - 10, 16, s1, 4, tigrRGB(120, 200, 255));
    draw_number(W / 2 + 10, 16, s2, 4, tigrRGB(255, 130, 130));

    return g_screen;
}

#ifdef PONG_SELFTEST
/* Layout + motion invariants, compiled by clang in tests/integration/test_tigr.py:
 *   - the two score numbers never touch the centre line
 *   - paddles stay inside the court and never move more than their speed
 *     (catches the per-frame target wobble that made them vibrate)
 */
#include <stdio.h>

static int is_score_colour(TPixel p) {
    /* exact-ish match for the two glyph colours; the ball is (255,220,70) and
     * the paddles are (230,230,240), so they must not be confused with them */
    int blue = (p.r < 170 && p.g > 185 && p.b > 245);
    int red  = (p.r > 245 && p.g < 170 && p.b < 170);
    return blue || red;
}

int main(void) {
    int fails = 0;
    int rev1 = 0, rev2 = 0;      /* direction reversals = visible vibration */
    int last1 = 0, last2 = 0;
    frame(0);
    for (int i = 1; i < 1200; i++) {
        int prev1 = p1y, prev2 = p2y;
        frame((unsigned)i);
        if (p1y < 0 || p1y > H - PH || p2y < 0 || p2y > H - PH) {
            printf("FAIL frame %d: paddle out of court (%d,%d)\n", i, p1y, p2y);
            fails++;
            break;
        }
        int d1 = p1y - prev1, d2 = p2y - prev2;
        if (d1 > 3 || d1 < -3 || d2 > 4 || d2 < -4) {
            printf("FAIL frame %d: paddle jump d1=%d d2=%d (speed 3/4)\n", i, d1, d2);
            fails++;
            break;
        }
        /* Oscillation shows up as sign flips of the per-frame delta, not as big
         * steps: the old per-frame target wobble moved ±speed every other frame. */
        if (d1 != 0) { if (last1 != 0 && ((d1 > 0) != (last1 > 0))) rev1++; last1 = d1; }
        if (d2 != 0) { if (last2 != 0 && ((d2 > 0) != (last2 > 0))) rev2++; last2 = d2; }
        /* one score on each side: blue must stay left of the centre line, red to
         * its right (a "band is clear" check alone passed while both numbers had
         * drifted onto the right half) */
        int blue_min = W, blue_max = -1, red_min = W, red_max = -1;
        for (int x = 0; x < W; x++)
            for (int y = 14; y < 40; y++) {
                TPixel p = g_screen->pix[y * W + x];
                if (p.r < 170 && p.g > 185 && p.b > 245) {
                    if (x < blue_min) blue_min = x;
                    if (x > blue_max) blue_max = x;
                } else if (p.r > 245 && p.g < 170 && p.b < 170) {
                    if (x < red_min) red_min = x;
                    if (x > red_max) red_max = x;
                }
            }
        if (blue_max < 0 || red_min == W) {
            printf("FAIL frame %d: missing score glyph (blue_max=%d red_min=%d)\n", i, blue_max, red_min);
            fails++;
            break;
        }
        if (blue_max >= W / 2 - 2 || red_min <= W / 2 + 2) {
            printf("FAIL frame %d: scores not centred (blue %d..%d, red %d..%d, line at %d)\n",
                   i, blue_min, blue_max, red_min, red_max, W / 2);
            fails++;
            break;
        }
    }
    if (!fails && (rev1 > 240 || rev2 > 240)) {
        printf("FAIL paddle oscillation: %d/%d direction reversals in 1200 frames\n", rev1, rev2);
        fails++;
    }
    if (!fails) {
        printf("pong selftest ok: 1200 frames, reversals %d/%d, scores centred on x=%d\n",
               rev1, rev2, W / 2);
    }
    return fails ? 1 : 0;
}
#endif
