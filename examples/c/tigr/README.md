# TIGR (TIny GRaphics) compiled by CFabric

[erkkah/tigr](https://github.com/erkkah/tigr) is a single-header 2D graphics
library whose drawing primitives are **pure software rasterisation** over a
`TPixel *pix` buffer. The platform layers (Cocoa/Objective-C on macOS, X11, GDI,
GL) live in separate files, so with `TIGR_HEADLESS` the core compiles as plain C
with no dependencies — which makes it an excellent real-world target.

The vendored files are unmodified upstream copies:

| File | Lines | Role |
| :--- | ---: | :--- |
| `tigr.h` | 366 | public API: `Tigr`, `TPixel`, all prototypes |
| `tigr_internal.h` | 155 | backend-facing structs (GL/X11/Win32 parts are `#if`'d out) |
| `tigr_bitmaps.c` | 405 | the rasteriser: clear/fill/line/rect/circle/plot/blit/clip |
| `tigr_utils.c` | 141 | UTF-8 helpers + `tigrReadFile` |
| `tigr_demo.c` | 73 | static scene: hash + PPM, diffed against clang in `make test` |
| `tigr_cart.c` | 89 | animated shapes cart (blits, tint, clip) |
| `tigr_pong.c` | 233 | **auto-playing Pong**: integer physics, two AI paddles, rect-drawn score |
| `tigr_pong_check.c` | 8 | clang driver for the cart's `PONG_SELFTEST` invariants |
| `tigr_sdl.c` | 130 | clang+SDL2 host: compiles the cart with CFabric and blits `Tigr::pix` |
| `tigr_cocoa.m` | 168 | **no-SDL** native macOS host: AppKit + CoreGraphics only |
| `tigr_host.h` | 70 | shared cart compiler (concatenates tigr + cart, calls `cf_compile`) |

## Run it

From the repository root, two commands:

```sh
make demo-tigr          # rasterise a scene -> tigr_demo.ppm (+ printed FNV hash)
open tigr_demo.ppm      # or: qlmanage -p tigr_demo.ppm

make demo-tigr-cocoa    # native AppKit window - no SDL, no GL, no third-party deps
make demo-tigr-pong     # auto-playing Pong in the same window
make demo-tigr-window   # shapes cart in an SDL2 window (needs: brew install sdl2)

./tigr_cocoa --cart tigr_pong.c      # any cart, any host
./tigr_sdl   --cart tigr_pong.c

# A cart may span several files. --include inlines each one (in order) after
# tigr and before the cart; --define prepends a #define, so one cart can have
# host-selectable variants without editing source:
./tigr_cocoa --define JUGGLER_HAM=1 \
             --include examples/c/juggler/graham_rt1.c \
             --include examples/c/juggler/bvh.c \
             --include examples/c/juggler/scene.c \
             --include examples/c/juggler/juggler_core.c \
             --cart examples/c/juggler/juggler_cart.c
```

The window sizes itself from the cart's first frame (`Tigr::w × Tigr::h`, 3× on
screen), so the 320×240 Pong cart and the 320×200 Juggler both fill it correctly,
and the title bar reports the achieved frame rate plus the cart's own render cost.

Both hosts build with clang and then **compile `tigr_cart.c` with CFabric at
startup** — the window shows JIT-compiled tigr rasterisation, not a pre-baked
image — and both produce the same framebuffer hash, so the presentation layer is
interchangeable. `make demo-tigr-cocoa` is the zero-dependency option (Cocoa
only); `make demo-tigr-window` needs SDL2 (`brew install sdl2` on macOS,
`sudo apt install libsdl2-dev` on Debian/Ubuntu).

Manual equivalents (same thing without make):

```sh
./cfabric examples/c/tigr/tigr_demo.c       # headless: writes tigr_demo.ppm

# macOS (Homebrew SDL2 path):
clang -O2 -Iinclude -Iexamples/c/tigr -I/opt/homebrew/include/SDL2 \
      -DTIGR_DIR="\"$PWD/examples/c/tigr\"" -o tigr_sdl examples/c/tigr/tigr_sdl.c \
      -L$PWD -lcfabric -L/opt/homebrew/lib -lSDL2 \
      -Wl,-rpath,$PWD -Wl,-rpath,/opt/homebrew/lib

# Linux (SDL2 via the system package, no Homebrew):
clang -O2 -Iinclude -Iexamples/c/tigr $(sdl2-config --cflags) \
      -DTIGR_DIR="\"$PWD/examples/c/tigr\"" -o tigr_sdl examples/c/tigr/tigr_sdl.c \
      -L$PWD -lcfabric $(sdl2-config --libs) -Wl,-rpath,$PWD

./tigr_sdl              # window, ESC to quit
./tigr_sdl 3            # headless: 3 frames + framebuffer hash, no window
```

`make test` runs `tests/integration/test_tigr.py`, which compiles the demo with both CFabric
and clang and requires the **hash and the full 230 KB PPM to be byte-identical**.

## Carts

A cart is any C file in this directory exposing `Tigr *frame(unsigned tick)`. The
host concatenates `tigr.h` + `tigr_internal.h` + `tigr_bitmaps.c` + `tigr_utils.c`
+ the cart, JIT-compiles it with CFabric, and calls `frame()` once per displayed
frame. State lives in the cart's statics, so a game just advances one step per
call — `tigr_pong.c` keeps the ball, both paddles and the score between frames and
rallies indefinitely.

The Pong cart's invariants are regression-tested (build `tigr_pong_check.c` with
`-DPONG_SELFTEST`): over 1200 frames the score glyphs never enter the centre band
each paddle's per-frame delta never reverses direction more than ~20% of the
time, and (from the score-placement bug) the blue glyph stays strictly left of
the centre line while the red one stays strictly right of it. That second check is what catches the *vibration* — with a target that is
re-rolled every frame the paddles still move at a legal speed, they just oscillate
(measured: 271/402 direction reversals before the fix, 6/8 after).

Two API details that bite:

- `tigrFillRect()` **insets by one pixel on each side** (it fills the inside of a
  1-px border); a 2-px wide bar becomes zero-width and vanishes. Use `tigrFill()`
  for thin/filled shapes and `tigrRect()` for outlines.
- `tigrPrint()` needs variadic function definitions, which CFabric does not have
  yet, so the Pong score is drawn as 3x5 rect glyphs. Each number is aligned
  *away* from the centre line (`draw_number_right(W/2-10, …)` and
  `draw_number(W/2+10, …)`); placing the left score at `W/2-40` put its 12 px
  glyph straight on top of the dashed line. `draw_number()` must be *left*-
  aligned from `x`: it used to place digits at fixed offsets `0, 4s, 8s` inside a
  3-digit field, so a 1-digit score appeared `8*scale` px too far right and both
  numbers drifted into the right half.

## Launching a window without SDL

`make demo-tigr-cocoa` builds `tigr_cocoa.m` (Objective-C, `-framework Cocoa`):

- `TigrView : NSView` keeps a `CGImage` created with
  `CGImageCreate(..., kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst, ...)`
  pointing straight at `Tigr::pix`, and draws it in `drawRect:` with
  `CGContextSetInterpolationQuality(ctx, kCGInterpolationNone)` so the 320x240
  pixels stay crisp at 3x. **No Y flip**: `CGContextDrawImage` already maps image
  row 0 to the top of the destination rect, which is exactly what the SDL host
  gets from `SDL_UpdateTexture`. (Adding the usual AppKit `translate` +
  `scale(1,-1)` flip makes the picture upside down relative to SDL — measured,
  see the self-test below.)
- an `NSTimer` at 1/60 s calls `frame(tick)` (the CFabric-compiled cart) and then
  `setNeedsDisplay:`.
- ESC terminates. `NSApplicationActivationPolicyRegular` gives it a Dock icon and
  focus when launched from a terminal.
- `./tigr_cocoa 3` renders headless without touching `NSApplication`; that is what
  `make test` uses, and it prints the same hash as `./tigr_sdl 3`.
- `./tigr_cocoa --orient` renders one frame, draws it through the *same* transform
  `drawRect:` uses into an offscreen bitmap and compares rows with the source
  (`rows_matching=240/240 upright`). With the naive AppKit flip restored it
  reports `0/240 INVERTED`, so the Y-axis orientation is now regression-tested.
- **Colour layout** matters as much as orientation: tigr stores `R,G,B,A` bytes,
  which is `kCGBitmapByteOrder32Big | kCGImageAlphaNoneSkipLast` for CoreGraphics
  and `SDL_PIXELFORMAT_ABGR8888` for SDL. The intuitive-looking
  `32Little | AlphaNoneSkipFirst` / `ARGB8888` both **swap red and blue**
  (a red rectangle rendered blue). `--dumpcolor` writes a 1x1 PNG through the
  view's exact `CGImage` layout and `tests/integration/test_tigr.py` decodes it as an
  independent oracle; the SDL side converts through `SDL_ConvertPixels`.

## Why the split

`tigrWindow()` on macOS is Objective-C (`tigr_osx.c`, 1,129 lines) and cannot be
compiled by CFabric — but it isn't needed: `Tigr` is a public struct, so the host
reads `screen->pix` directly and uploads it as an SDL texture. Keeping every SDL
call on the host side also means no SDL struct or union ever crosses into JIT'd
code, and the rendered function stays pure computation (usable unchanged from
bare-metal RISC-V, where the framebuffer would live in the data arena).

## Compiler fixes this needed

Compiling tigr surfaced four real gaps, all fixed in the compiler rather than by
patching the library:

1. **Struct parameters passed by value** — `tigrClear(bmp, tigrRGB(...))` is
   `TPixel` by value. Callee parameters of struct type now get their own
   memory copy from the address the caller passes.
2. **Struct returns used as arguments** — `f(g())` where both take/return a
   struct. The call result (an address into the callee's dying frame) is copied
   into a caller temp immediately, so the next callee's prologue cannot clobber it.
3. **`(*p) = value`** (parenthesised dereference as an assignment target) — used
   by tigr's UTF-8 decoder; previously a parse error.
4. **ARM64 >8 argument ABI** — `tigrBlitTint` has 9 int-class arguments; the
   caller masked the 9th into `x0` (clobbering parameter 0) instead of using the
   outgoing stack area, and the callee always read parameters from `x0..x8`.
   Both sides now follow AAPCS64. `tigrBlitAlpha` and `tigrBlitTint` both hit this.
5. **`fputc`/`fgetc`/`feof`/`ungetc`** were missing from the virtual `<stdio.h>`,
   so they became implicit variadic externs with garbage arguments.

Remaining gaps that tigr *does* exercise, left for later: `tigrPrint` needs
variadic function definitions (`va_list`), and `tigrLoadImage` needs `setjmp`
(the bundled inflater). Neither is used by the demo.
