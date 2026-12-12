/* ============================================================================
 * JUGGLER_CART.C — tigr glue for the 1987 Juggler scene.
 *
 * The cart owns no window: it renders into a 320x200 tigr bitmap and returns it,
 * and the host (Cocoa or SDL) presents it. That is what lets `./tigr_cocoa 24`
 * hash the framebuffer headlessly and compare it against the same cart built by
 * clang — see tests/integration/test_juggler.py.
 *
 *   make demo-juggler           # Graham's scene, animated, 60 fps
 *   make demo-juggler-ham       # same, quantised + dithered like HAM-6
 *
 * The quoted includes below are stripped by tigr_host.h, which inlines the same
 * files via --include. They exist so the cart also builds standalone with clang.
 * ========================================================================== */
#include "tigr.h"
#include "graham_rt1.c"
#include "bvh.c"
#include "scene.c"
#include "juggler_core.c"

#ifndef JUGGLER_DAT
#define JUGGLER_DAT "examples/c/juggler/juggler.dat"
#endif

#ifndef JUGGLER_HAM
#define JUGGLER_HAM 0
#endif

static Tigr *g_screen;
static unsigned char g_rgb[JUG_W * JUG_H * 3];
static int g_init_done;

Tigr *frame(unsigned i) {
    int n;

    if (!g_screen) {
        g_screen = tigrBitmap(JUG_W, JUG_H);
        if (!g_screen) return NULL;
        tigrClear(g_screen, tigrRGB(8, 8, 16));
    }

    if (!g_init_done) {
        g_init_done = 1;
        if (!jug_init(JUGGLER_DAT)) {
            printf("juggler: cannot parse '%s' (run from the repo root)\n", JUGGLER_DAT);
            return g_screen;
        }
    }
    if (!jug_ready) return g_screen;

    jug_frame(i, 1, JUGGLER_HAM, g_rgb);

    for (n = 0; n < JUG_W * JUG_H; n++) {
        unsigned char *p = &g_rgb[n * 3];
        g_screen->pix[n].r = p[0];
        g_screen->pix[n].g = p[1];
        g_screen->pix[n].b = p[2];
        g_screen->pix[n].a = 255;
    }
    return g_screen;
}
