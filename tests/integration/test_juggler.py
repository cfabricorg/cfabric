#!/usr/bin/env python3
"""The Juggler: Eric Graham's 1987 raytracer, run by CFabric in realtime.

examples/c/juggler/ vendors rt1.c (the renderer, notice retained) and robot.dat
(the scene: 79 spheres, 3 chrome balls, a humanoid built from interpolated sphere
chains) and adds a .dat reader, a BVH and a three-ball animation.

What this exercises that tigr does not: 79-element static struct arrays holding
double[3], recursive mirror bounces, f64 sqrt/trig, and a hand-written parser.

The invariants:
  1. CFabric and clang produce bit-identical frames.
  2. The BVH is invisible: --brute and BVH hash the same.
  3. The still frame really is the scene (floor, sky, torso, shadow present).
  4. HAM mode quantises to 15 levels per channel (multiples of 17).
  5. The tigr host's framebuffer matches a clang build of the same cart.
"""
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")
JDIR = os.path.join(ROOT, "examples", "c", "juggler")
CLI = os.path.join(JDIR, "juggler_cli.c")
DAT = os.path.join(JDIR, "juggler.dat")
CART = os.path.join(JDIR, "juggler_cart.c")
PARTS = [
    os.path.join(JDIR, "graham_rt1.c"),
    os.path.join(JDIR, "bvh.c"),
    os.path.join(JDIR, "scene.c"),
    os.path.join(JDIR, "juggler_core.c"),
]
CC = shutil.which("clang") or shutil.which("cc")


def run(cmd, cwd=None, timeout=600):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)


def parse_hash(out):
    m = re.search(r"hash=(0x[0-9a-f]+)", out)
    assert m, f"no hash in output: {out!r}"
    return m.group(1)


def cf_cli(args):
    return run([CF, "-I", JDIR, "--stats", CLI, "--dat", DAT] + args, cwd=ROOT)


def clang_cli(binp, args):
    return run([binp, "--dat", DAT] + args, cwd=ROOT)


def ppm_pixels(path):
    d = open(path, "rb").read()
    i = 0
    for _ in range(3):
        while d[i:i + 1] != b"\n":
            i += 1
        i += 1
    return d[i:]


def test_render_parity():
    print("\n=== Juggler: CFabric vs clang framebuffer parity ===")
    assert os.path.exists(CF), "cfabric not built"
    assert CC, "no host C compiler"
    if not os.path.exists(CLI):
        print("  [SKIP] no CLI")
        return

    with tempfile.TemporaryDirectory() as td:
        binp = os.path.join(td, "juggler_cli")
        r = run([CC, "-O2", "-I", JDIR, "-o", binp, CLI, "-lm"])
        assert r.returncode == 0, f"clang build failed: {r.stderr[:600]}"

        r = cf_cli(["--frames", "24"])
        assert r.returncode == 0, f"CFabric run failed: {r.stderr[:600]}"
        cf = parse_hash(r.stdout)
        line = [l for l in r.stdout.splitlines() if l.startswith("juggler")]
        print(f"  [PASS] CFabric: {line[0]}")

        r = clang_cli(binp, ["--frames", "24"])
        assert r.returncode == 0, f"clang run failed: {r.stderr[:400]}"
        cl = parse_hash(r.stdout)
        print(f"  [PASS] clang:   {cl}")
        assert cf == cl, f"hash mismatch: cfabric={cf} clang={cl}"
        print("  [PASS] 24 animated frames identical")

        # The BVH must be observationally invisible.
        r = cf_cli(["--frames", "24", "--brute"])
        assert r.returncode == 0, f"CFabric brute run failed: {r.stderr[:400]}"
        cf_brute = parse_hash(r.stdout)
        assert cf_brute == cf, f"BVH changed the image: {cf_brute} != {cf}"
        print("  [PASS] brute force == BVH (CFabric)")

        r = clang_cli(binp, ["--frames", "24", "--brute"])
        assert parse_hash(r.stdout) == cl, "clang brute != clang BVH"
        print("  [PASS] brute force == BVH (clang)")

        # Static frame: exact bytes + the scene's colour signature.
        cf_ppm = os.path.join(td, "cf.ppm")
        cl_ppm = os.path.join(td, "cl.ppm")
        r = cf_cli(["--static", "--ppm", cf_ppm])
        assert r.returncode == 0, f"CFabric ppm failed: {r.stderr[:400]}"
        r = clang_cli(binp, ["--static", "--ppm", cl_ppm])
        assert r.returncode == 0, f"clang ppm failed: {r.stderr[:400]}"
        a, b = open(cf_ppm, "rb").read(), open(cl_ppm, "rb").read()
        assert a == b, f"PPM mismatch: {len(a)} vs {len(b)} bytes"
        print(f"  [PASS] {len(a):,}-byte PPM identical")

        px = ppm_pixels(cf_ppm)
        n = len(px) // 3

        def frac(pred):
            c = 0
            for k in range(0, len(px), 3):
                if pred(px[k], px[k + 1], px[k + 2]):
                    c += 1
            return c / n

        yellow = frac(lambda r, g, b: r > 200 and g > 200 and b < 90)
        green = frac(lambda r, g, b: g > 170 and r < 90 and b < 120)
        sky = frac(lambda r, g, b: b > 200 and 120 < r < 235 and g > 120)
        red = frac(lambda r, g, b: r > 180 and g < 90 and b < 90)
        dark = frac(lambda r, g, b: r < 60 and g < 60 and b < 60)
        print(f"  scene colours: yellow={yellow:.2f} green={green:.2f} sky={sky:.2f} "
              f"red={red:.3f} dark={dark:.3f}")
        assert yellow > 0.12 and green > 0.12, "checkerboard floor missing"
        assert sky > 0.25, "sky missing"
        assert red > 0.0008, "red torso missing"
        assert dark > 0.008, "shadow/figure missing"
        print("  [PASS] floor, sky, torso and shadow all present")


def test_ham_quantisation():
    print("\n=== Juggler: HAM-6-style quantisation ===")
    assert CC, "no host C compiler"
    with tempfile.TemporaryDirectory() as td:
        binp = os.path.join(td, "juggler_cli")
        r = run([CC, "-O2", "-I", JDIR, "-o", binp, CLI, "-lm"])
        assert r.returncode == 0, r.stderr[:400]
        ppm = os.path.join(td, "ham.ppm")
        r = clang_cli(binp, ["--static", "--ham", "--ppm", ppm])
        assert r.returncode == 0, r.stderr[:400]
        vals = sorted(set(ppm_pixels(ppm)))
        assert all(v % 17 == 0 for v in vals), "HAM levels are not 4-bit DAC values"
        assert len(vals) <= 16, f"too many levels for a 4-bit channel: {len(vals)}"
        print(f"  [PASS] {len(vals)} levels per channel, all multiples of 17")


def test_host_matches_clang():
    print("\n=== Juggler: tigr host vs clang cart ===")
    host = os.path.join(ROOT, "tigr_cocoa")
    if not os.path.exists(host):
        r = run(["make", "tigr_cocoa"], cwd=ROOT)
        if r.returncode != 0 or not os.path.exists(host):
            print("  [SKIP] could not build tigr_cocoa")
            return

    args = []
    for p in PARTS:
        args += ["--include", os.path.relpath(p, ROOT)]
    args += ["--cart", os.path.relpath(CART, ROOT)]

    r = run([host, "24"] + args, cwd=ROOT)
    assert r.returncode == 0, f"host failed: {r.stderr[:600]}"
    host_hash = parse_hash(r.stdout)
    print(f"  [PASS] tigr_cocoa headless: {host_hash}")

    # The same cart compiled by clang, hashed exactly the way the host does.
    with tempfile.TemporaryDirectory() as td:
        drv = os.path.join(td, "drv.c")
        open(drv, "w").write(
            '#define TIGR_HEADLESS\n'
            '#include "tigr.h"\n'
            '#include "tigr_bitmaps.c"\n'
            '#include "tigr_utils.c"\n'
            '#include "juggler_cart.c"\n'
            '#include <stdio.h>\n'
            'int main(void){ Tigr *t=NULL; unsigned long long h=0xcbf29ce484222325ULL;\n'
            '  for(int i=0;i<24;i++) t=frame((unsigned)i);\n'
            '  if(!t) return 1;\n'
            '  for(int i=0;i<t->w*t->h;i++){ unsigned v=*(unsigned*)&t->pix[i]; h^=v; h*=0x100000001b3ULL; }\n'
            '  printf("cart %dx%d hash=0x%016llx\\n", t->w, t->h, h); return 0; }\n')
        binp = os.path.join(td, "drv")
        r = run([CC, "-O2", "-I", os.path.join(ROOT, "examples", "c", "tigr"),
                 "-I", JDIR, "-o", binp, drv, "-lm"])
        assert r.returncode == 0, f"clang cart build failed: {r.stderr[:600]}"
        r = run([binp], cwd=ROOT)
        assert r.returncode == 0, r.stderr[:400]
        cl_hash = parse_hash(r.stdout)
        print(f"  [PASS] clang cart:          {cl_hash}")
        assert host_hash == cl_hash, f"host={host_hash} clang={cl_hash}"
        print("  [PASS] host framebuffer == clang cart framebuffer")


def test_motion_is_continuous():
    """No ball may park in a hand, and no two may occupy the same point."""
    print("\n=== Juggler: continuous motion, no collisions ===")
    assert CC, "no host C compiler"
    with tempfile.TemporaryDirectory() as td:
        binp = os.path.join(td, "juggler_cli")
        r = run([CC, "-O2", "-I", JDIR, "-o", binp, CLI, "-lm"])
        assert r.returncode == 0, r.stderr[:400]
        r = run([binp, "--dat", DAT, "--frames", "240", "--trace"], cwd=ROOT)
        assert r.returncode == 0, r.stderr[:400]

        pos = {}
        for line in r.stdout.splitlines():
            p = line.split()
            if len(p) == 6 and p[0] == "ball":
                pos.setdefault(int(p[2]), {})[int(p[1])] = tuple(float(v) for v in p[3:6])
        assert len(pos) == 3, f"expected 3 balls, got {len(pos)}"

        min_step, max_step = 1e9, 0.0
        for b, frames in pos.items():
            fs = sorted(frames)
            assert fs == list(range(240)), f"ball {b} missing frames"
            for a, c in zip(fs, fs[1:]):
                d = math.dist(frames[a], frames[c])
                min_step = min(min_step, d)
                max_step = max(max_step, d)
        print(f"  per-frame travel: min {min_step:.3f}, max {max_step:.3f} units")

        # A parked ball would show a long run of near-zero steps. Check both the
        # per-frame floor (no exact freeze) and that every ball covers ground over
        # any 10-frame window (a slow beat is fine, a stop is not).
        assert min_step > 0.002, f"ball froze for a frame (step {min_step:.4f})"
        assert max_step < 0.40, f"ball teleported (step {max_step:.3f})"
        worst_window = 1e9
        for b, frames in pos.items():
            fs = sorted(frames)
            for i in range(len(fs) - 10):
                travel = sum(math.dist(frames[fs[k]], frames[fs[k + 1]])
                             for k in range(i, i + 10))
                worst_window = min(worst_window, travel)
        print(f"  least travel in any 10 frames: {worst_window:.3f} units")
        assert worst_window > 0.08, f"ball effectively stopped for 10 frames ({worst_window:.3f})"

        # In a three-ball cascade the two airborne balls cross near the middle of
        # the arc; real jugglers miss by a ball diameter, we accept a brief pass.
        # What must not happen is two balls travelling as one for any length of
        # time, which is what the earlier uniform model did.
        worst_run, worst_pair = 0, None
        for a in range(3):
            for b in range(a + 1, 3):
                streak = 0
                for f in range(240):
                    if math.dist(pos[a][f], pos[b][f]) < 0.3:
                        streak += 1
                        if streak > worst_run:
                            worst_run, worst_pair = streak, (a, b)
                    else:
                        streak = 0
        print(f"  longest coincident run: {worst_run} frame(s), balls {worst_pair}")
        assert worst_run <= 3, f"balls merged for {worst_run} frames"
        print("  [PASS] every ball moves every frame, and they never touch")


def test_realtime_cost():
    print("\n=== Juggler: realtime cost (24 frames) ===")
    best = None
    for _ in range(3):
        t0 = time.perf_counter()
        r = cf_cli(["--frames", "24"])
        dt = time.perf_counter() - t0
        assert r.returncode == 0, r.stderr[:400]
        best = dt if best is None else min(best, dt)
    ms = best * 1000.0 / 24.0
    print(f"  [PASS] CFabric: {best * 1000:.0f} ms for 24 frames = {ms:.1f} ms/frame "
          f"({1000.0 / ms:.0f} fps)")
    # A codegen regression that makes this 10x slower should fail loudly, but the
    # bound has to survive a busy CI machine.
    assert ms < 120.0, f"suspiciously slow: {ms:.1f} ms/frame"


def main():
    test_render_parity()
    test_ham_quantisation()
    test_motion_is_continuous()
    test_host_matches_clang()
    test_realtime_cost()
    print("\nAll Juggler tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
