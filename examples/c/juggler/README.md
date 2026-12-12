# The Juggler — Eric Graham's 1987 raytracer, live

```
make demo-juggler        # 320x200, animated, 60 fps in a Cocoa window
make demo-juggler-ham    # the same, quantised like a 4-bit-per-channel HAM-6 display
```

This is not a homage drawn from scratch. It is **Eric Graham's actual renderer**
running **Eric Graham's actual scene**, compiled by CFabric and animated at 60 fps.

## What is whose

| File | Origin |
| :--- | :--- |
| `graham_rt1.c` | `rt1.c` from Graham's 1987 distribution. Copyright 1987 Eric Graham, notice retained: *"Permission is granted to copy and modify this file, provided that this notice is retained."* |
| `juggler.dat` | `robot.dat` from the same distribution: 13 objects, 9 interpolated chains, **79 spheres**, 1 lamp, camera `(-10,-4,5.5)`, angles `[-10,20]`, focal 35. |
| `scene.c` | **New.** The published C has no `.dat` reader — the parser lived inside the `ssg` Amiga binary. Written here from the archived format description. |
| `bvh.c` | **New.** Sphere BVH. 1987 had 512 KB and an hour per frame; this is what makes the identical algorithm realtime. |
| `juggler_core.c` | **New.** Three-ball animation, arm swing, pixel pump, tone mapping. |
| `juggler_cart.c` | **New.** tigr glue: renders into a `Tigr` bitmap and returns it. |
| `juggler_cli.c` | **New.** Headless driver used by the tests and the benchmark. |

Source: <https://github.com/AlphaPixel/Eric-Graham-1987-Juggler-Raytracer-1.0>
(archive of the recovered disk, published by the author's permission with an
attribution clause). We deliberately do **not** use `rt2.c` from that archive:
its header is more restrictive than `rt1.c`'s, and its contents (a one-sphere
stub `setup()` and the HAM encoder) are exactly the parts reimplemented here.

## Deviations from 1987

1. **`reflect()` is the law of reflection.** The published `rt1.c` ends it with
   `y[k] = xv*v[k] / (xn*n[k])`, dividing by the normal's components — any
   axis-aligned normal gives `n[k] == 0` and most sphere normals give nonsense.
   The function's own comment says "law of reflection" and its decomposition
   (`v = n(x·n) - x`) yields `y = xv*v - xn*n`, i.e. `x - 2(x·n)n`. That is what
   ships, and the rendered frame is the test.
2. **Mirror recursion is bounded** at 32 bounces. The original had no limit.
   The deepest bounce observed on the shipped scene is 6.
3. **The animation camera is staged, and it orbits.** `robot.dat`'s `-10°` is a
   still-life framing: a ball thrown above the head leaves the frame. The demo
   drops the camera to waist height (`z 3.3`), levels it to `-2°` and uses focal
   25, which puts the horizon near the middle and leaves room for the arc — the
   framing the 1987 animation used. On top of that the camera **circles the
   juggler** at 5°/s (72 s per revolution), which is our addition to the classic:
   the checkerboard, the shadow and the reflections sweep past while the figure
   stays centred. `--orbit-rate` sets the speed and `--no-orbit` pins it, and `--orbit-swing` (bare flag = 40, or `--orbit-swing X`)
   swings ±X° around the classic three-quarter view instead of a full revolution
   so the pattern reads clearly the whole time; `juggler_cli --dat-camera` --dat-camera` still renders Graham's exact still view.
4. **The animation is ours, and it is simulated.** The 24 per-frame scene files
   of the original were never published — only the static `robot.dat` pose.
   All three balls run **one closed circuit, one after the other**: the right
   hand throws a **low direct pass** across the front of the figure (0.7 s,
   rising only ~0.5 units, in front of chest and chin — both hands sit about a
   unit in front of the body), and the left hand returns the ball on a **high
   arc over the head** (1.7 s, apex 3.1 units above the hand). The balls are
   staggered by a third of the 2.4 s lap, which strings them evenly around the
   loop: at any instant one ball is crossing low, one is climbing from the left
   hand and one is near the top of the arc. Because every ball is at a
   different phase of the same lap, no two can ever meet — the closest
   approach over 260 frames is **1.96 units**, a full three ball-diameters.
   Flight is integrated under gravity (semi-implicit Euler, 240 Hz) and the
   release velocity is solved so the ball meets the receiving hand at the
   scheduled arrival.
   The hands never sit still either: each traces a small ellipse (0.30 rad of
   lift, 0.12 rad of sweep, a quarter period apart) and peaks exactly on its
   throw beat, so the catch point — and with it every throw — moves all the
   time. The figure bobs as well — torso, head and arms
   ride 0.26 units up on every beat — and the **legs bend**: the hip follows the
   bob and the foot stays planted, with a cubic taper down the chain, so the knee
   rises and falls by roughly half the bob. The hands aim the throws from
   wherever that puts them.
5. **HAM is approximated.** `--ham` quantises each channel to the 15 levels of a
   4-bit DAC with a 2×2 ordered dither. The real HAM-6 mode encoded
   "modify one channel of the previous pixel" in the Denise chip, not in this
   program, so this reproduces the *look*, not the bitstream.

## Numbers (Apple M1, 320×200, 24 frames)

| Engine | 24 frames | ms/frame | ≥ fps |
| :--- | ---: | ---: | ---: |
| **CFabric, BVH** | 196 ms | **8.2** | 122 |
| CFabric, brute force (79 spheres) | 835 ms | 34.8 | 29 |
| clang `-O2`, BVH | 158 ms | 6.6 | 152 |

CFabric is within **1.24×** of clang on this workload and the BVH is a **4.3×**
win over testing every sphere every ray. The window is capped at 60 fps by the
host's `NSTimer`, so both engines sit at the cap with headroom; the title bar
shows the achieved rate and the cart's actual render cost.

For scale: 320×200, 24 frames, HAM-6, on a 7.14 MHz Amiga 1000 — commonly
reported at **45 minutes to an hour per frame**, i.e. the better part of a day
for the loop you can now watch live.

## Verification

`tests/integration/test_juggler.py` (part of `make test`) asserts:

- 24 animated frames hash identically under CFabric and clang `-O2`;
- `--brute` and the BVH hash identically (the acceleration is unobservable);
- the still frame is byte-identical to clang's, and contains the checkered floor,
  the sky, the red torso and the shadow;
- HAM output uses only 4-bit DAC levels (multiples of 17, at most 16 of them);
- the tigr host's framebuffer matches a clang build of the same cart, pixel for
  pixel;
- CFabric leaves the 24-frame budget under 120 ms/frame even on a busy machine.

## Compiler surface this exercises

79-element static array of structs containing `double[3]`, interpolated sphere
chains, recursion through `mirror()`, `sqrt`/`sin`/`cos`, a hand-written decimal
parser with no `malloc`, and IEEE inf/NaN paths from the original's geometry
code — all of it matched against clang bit for bit.
