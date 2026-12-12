#!/usr/bin/env python3
"""Real-library test: TIGR (TIny GRaphics) CPU rasteriser compiled by CFabric.

examples/c/tigr/ vendors tigr's backend-free core (tigr_bitmaps.c + tigr_utils.c,
with TIGR_HEADLESS) — the same drawing primitives, alpha/tint blits, clipping
and bitmap font that a tigr program uses, minus the platform window layer
(Objective-C on macOS, X11, GDI, GL), which the SDL host in tigr_sdl.c replaces.

The demo renders a fixed scene and prints an FNV-1a hash of the 320x240 RGBA
framebuffer plus a PPM. Both must match a clang build of the identical source.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CART_HASHES = {}   # cart -> {host: hash}, compared across hosts
CF = os.path.join(ROOT, "cfabric")
DEMO = os.path.join(ROOT, "examples", "c", "tigr", "tigr_demo.c")


def run(cmd, cwd=None, timeout=180):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)


def test_tigr_demo():
    print("\n=== TIGR rasteriser (real library) ===")
    cc = shutil.which("clang") or shutil.which("cc")
    assert os.path.exists(CF), "cfabric not built"
    if not cc:
        print("  [SKIP] no host C compiler for the reference build")
        return

    with tempfile.TemporaryDirectory() as cf_dir, tempfile.TemporaryDirectory() as ref_dir:
        # CFabric: JIT-compiles tigr + the demo and runs it natively.
        r = run([CF, "--stats", DEMO], cwd=cf_dir)
        assert r.returncode == 0, f"CFabric build/run failed: {r.stderr[:800]}"
        cf_hash = [l for l in r.stdout.splitlines() if l.startswith("tigr 320x240")]
        assert cf_hash, f"no hash line from CFabric run: {r.stdout!r} {r.stderr!r}"
        print(f"  [PASS] CFabric: {cf_hash[0]}")

        # clang reference: same source, freestanding-ish (uses libc).
        ref_bin = os.path.join(ref_dir, "tigr_ref")
        r = run([cc, "-O2", "-o", ref_bin, DEMO])
        assert r.returncode == 0, f"clang build failed: {r.stderr[:800]}"
        r = run([ref_bin], cwd=ref_dir)
        assert r.returncode == 0, f"clang run failed: {r.stderr[:400]}"
        ref_hash = [l for l in r.stdout.splitlines() if l.startswith("tigr 320x240")]
        print(f"  [PASS] clang:   {ref_hash[0]}")

        assert cf_hash[0] == ref_hash[0], (
            f"framebuffer hash mismatch:\n  cfabric={cf_hash[0]}\n  clang  ={ref_hash[0]}"
        )
        print("  [PASS] framebuffer hash identical")

        cf_ppm = os.path.join(cf_dir, "tigr_demo.ppm")
        ref_ppm = os.path.join(ref_dir, "tigr_demo.ppm")
        for p in (cf_ppm, ref_ppm):
            assert os.path.exists(p), f"missing {p}"
        a, b = open(cf_ppm, "rb").read(), open(ref_ppm, "rb").read()
        assert len(a) == len(b) and a == b, (
            f"PPM mismatch: cfabric={len(a)} bytes, clang={len(b)} bytes"
        )
        print(f"  [PASS] {len(a):,}-byte PPM identical")


def test_sdl_host_headless():
    """Build the SDL host and run it without a window (deterministic frames)."""
    print("\n=== TIGR SDL host (headless frames) ===")
    cc = shutil.which("clang") or shutil.which("cc")
    sdl_inc = "/opt/homebrew/include/SDL2"
    if not cc or not os.path.isdir(sdl_inc):
        print("  [SKIP] SDL2 headers not found (brew install sdl2)")
        return
    src = os.path.join(ROOT, "examples", "c", "tigr", "tigr_sdl.c")
    with tempfile.TemporaryDirectory() as td:
        binp = os.path.join(td, "tigr_sdl")
        tigr_dir = os.path.join(ROOT, "examples", "c", "tigr")
        r = run([cc, "-O2", "-I" + os.path.join(ROOT, "include"),
                 "-I" + tigr_dir, "-I" + sdl_inc,
                 '-DTIGR_DIR="%s"' % tigr_dir, "-o", binp, src,
                 "-L" + ROOT, "-lcfabric", "-L/opt/homebrew/lib", "-lSDL2",
                 "-Wl,-rpath," + ROOT, "-Wl,-rpath,/opt/homebrew/lib"])
        if r.returncode != 0:
            print(f"  [SKIP] SDL host build failed: {r.stderr.splitlines()[0][:120]}")
            return
        r = run([binp, "3"], cwd=td)
        assert r.returncode == 0, f"headless run failed: {r.stderr[:400]}"
        line = [l for l in r.stdout.splitlines() if l.startswith("tigr_sdl headless")]
        assert line, f"no output: {r.stdout!r}"
        print(f"  [PASS] {line[0]}")
        CART_HASHES.setdefault("tigr_cart.c", {})["sdl"] = line[0].split("hash=")[1]

        # Animated cart with persistent game state (auto-playing Pong).
        r = run([binp, "600", "--cart", "tigr_pong.c"], cwd=td)
        assert r.returncode == 0, f"pong run failed: {r.stderr[:400]}"
        line = [l for l in r.stdout.splitlines() if l.startswith("tigr_sdl headless")]
        assert line, f"no pong output: {r.stdout!r}"
        print(f"  [PASS] pong {line[0]}")
        CART_HASHES.setdefault("tigr_pong.c", {})["sdl"] = line[0].split("hash=")[1]


def png_first_pixel_rgb(path):
    """Minimal PNG decoder for the 1x1 8-bit RGB/RGBA files CGImageDestination writes."""
    import struct, zlib
    d = open(path, "rb").read()
    assert d[:8] == b"\x89PNG\r\n\x1a\n", "not a PNG"
    pos, idat, w, h, ct = 8, b"", 0, 0, 0
    while pos < len(d):
        ln = struct.unpack(">I", d[pos:pos + 4])[0]
        typ = d[pos + 4:pos + 8]
        data = d[pos + 8:pos + 8 + ln]
        if typ == b"IHDR":
            w, h, _bd, ct = struct.unpack(">IIBB", data[:10])
        elif typ == b"IDAT":
            idat += data
        elif typ == b"IEND":
            break
        pos += 12 + ln
    raw = zlib.decompress(idat)
    bpp = 3 if ct == 2 else 4
    row = raw[1:1 + w * bpp]          # single scanline, filter byte first
    return row[0], row[1], row[2]


def test_cocoa_color_channels():
    """The view's CGImage layout must not swap R and B (PNG is the oracle)."""
    print("\n=== TIGR Cocoa colour channels ===")
    cc = shutil.which("clang")
    if not cc or sys.platform != "darwin":
        print("  [SKIP] needs macOS + clang")
        return
    src = os.path.join(ROOT, "examples", "c", "tigr", "tigr_cocoa.m")
    tigr_dir = os.path.join(ROOT, "examples", "c", "tigr")
    with tempfile.TemporaryDirectory() as td:
        binp = os.path.join(td, "tigr_cocoa")
        r = run([cc, "-O2", "-fobjc-arc", "-I" + os.path.join(ROOT, "include"),
                 "-I" + tigr_dir, '-DTIGR_DIR="%s"' % tigr_dir,
                 "-o", binp, src, "-L" + ROOT, "-lcfabric", "-framework", "Cocoa",
                 "-framework", "ImageIO", "-framework", "AudioToolbox",
                 "-Wl,-rpath," + ROOT])
        if r.returncode != 0:
            print(f"  [SKIP] build failed: {r.stderr.splitlines()[0][:120]}")
            return
        png = os.path.join(td, "one.png")
        r = run([binp, "--dumpcolor", png], cwd=td)
        assert r.returncode == 0, f"dumpcolor failed: {r.stdout}{r.stderr}"
        rgb = png_first_pixel_rgb(png)
        assert rgb == (200, 40, 40), f"R/B swapped: CGImage wrote rgb={rgb}, expected (200,40,40)"
        print(f"  [PASS] tigr TPixel(200,40,40) -> PNG rgb={rgb}")


def test_sdl_color_channels():
    print("\n=== TIGR SDL colour channels ===")
    cc = shutil.which("clang") or shutil.which("cc")
    sdl_inc = "/opt/homebrew/include/SDL2"
    if not cc or not os.path.isdir(sdl_inc):
        print("  [SKIP] SDL2 headers not found")
        return
    src = os.path.join(ROOT, "examples", "c", "tigr", "tigr_sdl.c")
    tigr_dir = os.path.join(ROOT, "examples", "c", "tigr")
    with tempfile.TemporaryDirectory() as td:
        binp = os.path.join(td, "tigr_sdl")
        r = run([cc, "-O2", "-I" + os.path.join(ROOT, "include"), "-I" + tigr_dir,
                 "-I" + sdl_inc, '-DTIGR_DIR="%s"' % tigr_dir, "-o", binp, src,
                 "-L" + ROOT, "-lcfabric", "-L/opt/homebrew/lib", "-lSDL2",
                 "-Wl,-rpath," + ROOT, "-Wl,-rpath,/opt/homebrew/lib"])
        if r.returncode != 0:
            print(f"  [SKIP] build failed: {r.stderr.splitlines()[0][:120]}")
            return
        r = run([binp, "--dumpcolor"], cwd=td)
        assert r.returncode == 0, f"dumpcolor failed: {r.stdout}{r.stderr}"
        line = [l for l in r.stdout.splitlines() if "dumpcolor" in l]
        assert line, f"no output: {r.stdout!r}"
        print(f"  [PASS] {line[0]}")


def test_cocoa_host_headless():
    """Build the Cocoa host (Objective-C, no SDL) and render frames headless."""
    print("\n=== TIGR Cocoa host (headless frames) ===")
    cc = shutil.which("clang")
    if not cc or sys.platform != "darwin":
        print("  [SKIP] needs macOS + clang")
        return
    src = os.path.join(ROOT, "examples", "c", "tigr", "tigr_cocoa.m")
    tigr_dir = os.path.join(ROOT, "examples", "c", "tigr")
    with tempfile.TemporaryDirectory() as td:
        binp = os.path.join(td, "tigr_cocoa")
        r = run([cc, "-O2", "-fobjc-arc", "-I" + os.path.join(ROOT, "include"),
                 "-I" + tigr_dir, '-DTIGR_DIR="%s"' % tigr_dir,
                 "-o", binp, src, "-L" + ROOT, "-lcfabric", "-framework", "Cocoa",
                 "-framework", "ImageIO", "-framework", "AudioToolbox",
                 "-Wl,-rpath," + ROOT])
        if r.returncode != 0:
            print(f"  [SKIP] Cocoa host build failed: {r.stderr.splitlines()[0][:120]}")
            return
        r = run([binp, "3"], cwd=td)
        assert r.returncode == 0, f"headless run failed: {r.stderr[:400]}"
        line = [l for l in r.stdout.splitlines() if l.startswith("tigr_cocoa headless")]
        assert line, f"no output: {r.stdout!r}"
        print(f"  [PASS] {line[0]}")
        CART_HASHES.setdefault("tigr_cart.c", {})["cocoa"] = line[0].split("hash=")[1]

        r = run([binp, "600", "--cart", "tigr_pong.c"], cwd=td)
        assert r.returncode == 0, f"pong run failed: {r.stderr[:400]}"
        line = [l for l in r.stdout.splitlines() if l.startswith("tigr_cocoa headless")]
        assert line, f"no pong output: {r.stdout!r}"
        print(f"  [PASS] pong {line[0]}")
        CART_HASHES.setdefault("tigr_pong.c", {})["cocoa"] = line[0].split("hash=")[1]

        # Y-orientation: the Cocoa presentation must keep tigr's row 0 at the top,
        # i.e. match what the SDL host uploads (SDL_UpdateTexture is top-down).
        r = run([binp, "--orient"], cwd=td)
        assert r.returncode == 0, (
            f"orientation self-test failed (Y axis inverted vs SDL):\n{r.stdout}{r.stderr}"
        )
        line = [l for l in r.stdout.splitlines() if l.startswith("tigr_cocoa orient")]
        assert line, f"no orientation output: {r.stdout!r}"
        print(f"  [PASS] {line[0]}")


def test_pong_invariants():
    """Score must not touch the centre line; paddles must not oscillate."""
    print("\n=== TIGR Pong cart invariants ===")
    cc = shutil.which("clang")
    if not cc:
        print("  [SKIP] no clang")
        return
    tigr_dir = os.path.join(ROOT, "examples", "c", "tigr")
    src = os.path.join(tigr_dir, "tigr_pong_check.c")
    with tempfile.TemporaryDirectory() as td:
        binp = os.path.join(td, "pongcheck")
        r = run([cc, "-O1", "-I" + tigr_dir, "-DPONG_SELFTEST", "-o", binp, src])
        assert r.returncode == 0, f"self-test build failed: {r.stderr[:400]}"
        r = run([binp], cwd=td)
        assert r.returncode == 0, f"Pong invariants violated:\n{r.stdout}{r.stderr}"
        line = [l for l in r.stdout.splitlines() if "selftest ok" in l]
        assert line, f"no self-test output: {r.stdout!r}"
        print(f"  [PASS] {line[0]}")


def test_hosts_agree():
    print("\n=== TIGR hosts render the same framebuffer ===")
    checked = 0
    for cart, hosts in CART_HASHES.items():
        if len(hosts) == 2:
            assert hosts["sdl"] == hosts["cocoa"], (
                f"{cart}: sdl={hosts['sdl']} cocoa={hosts['cocoa']}")
            print(f"  [PASS] {cart}: {hosts['sdl']}")
            checked += 1
    if checked == 0:
        print("  [SKIP] need both hosts built")


def main():
    test_tigr_demo()
    test_sdl_host_headless()
    test_cocoa_host_headless()
    test_cocoa_color_channels()
    test_sdl_color_channels()
    test_pong_invariants()
    test_hosts_agree()
    print("\nAll TIGR tests passed!")
    sys.exit(0)


if __name__ == "__main__":
    main()
