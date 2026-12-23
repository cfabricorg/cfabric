#!/usr/bin/env python3
"""Sega Genesis / Mega Drive (M68000) backend tests.

Checks:
  - Cartridge structure: 68000 vector table, SEGA header, 1 MiB padding,
    header checksum, and the ROM-to-RAM startup stub.
  - Execution: the ROM is run on the host 68000 runner with a minimal VDP
    model, and the dumped VRAM/CRAM is rendered back into pixels.  The colour
    bar bring-up ROM must produce the expected palette and bars, and the
    Mandelbrot example must produce a non-uniform image with a black interior.
  - Globals: initialized and zero-initialized globals live in work RAM and
    survive the ROM-to-RAM copy.
  - Rejections: object output and images that do not fit in work RAM report
    clear diagnostics.

The runner needs a host C compiler; without one the execution checks skip.
"""
import os
import struct
import subprocess
import sys
import tempfile
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
HELLO = os.path.join(ROOT, "examples", "genesis_hello.c")
EXAMPLE = os.path.join(ROOT, "examples", "mandelbrot_genesis.c")
RUNNER_SRC = os.path.join(ROOT, "tests", "backends", "68k", "m68k_run.c")

ROM_SIZE = 0x100000
ENTRY = 0x220
SPIN = 0x200
STACK_TOP = 0x00FFFFF0
RAM_BASE = 0x00FF0000
W, H = 256, 224


def run(cmd, timeout=300):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def build(source, out, extra=()):
    return run([CF, "--arch=genesis"] + list(extra) + ["-o", out, source])


def u32be(data, off):
    return struct.unpack_from(">I", data, off)[0]


def u16be(data, off):
    return struct.unpack_from(">H", data, off)[0]


# ---------------------------------------------------------------------------
# VDP dump -> pixels
# ---------------------------------------------------------------------------

def gen_color(i):
    """The examples' Genesis palette (0000 BBB0 GGG0 RRR0)."""
    if i <= 0:
        return 0
    if i <= 5:
        b, g, r = i + 2, 0, 0
    elif i <= 9:
        b, g, r = 7, (i - 5) * 2 - 1, 0
    elif i <= 12:
        b, g, r = 0, 7, (i - 9) * 2
    else:
        b, g, r = i - 12, 15 - i, 7
    return (b << 9) | (g << 5) | (r << 1)


def vdp_render(dump):
    """Render plane A (32x28 tiles) from a VDP dump. Returns (pixels, palette)."""
    vram = dump[0:0x10000]
    cram = dump[0x10000:0x10080]
    regs = dump[0x10080:0x100A0]
    plane = (regs[2] & 0x38) << 10
    palette = [u16be(cram, i * 2) for i in range(16)]
    pixels = []
    for y in range(H):
        for x in range(W):
            ea = plane + ((y // 8) * 32 + (x // 8)) * 2
            entry = u16be(vram, ea)
            tile = entry & 0x7FF
            pal = (entry >> 13) & 3
            row = vram[tile * 32 + (y % 8) * 4: tile * 32 + (y % 8) * 4 + 4]
            bit = 7 - (x % 8)
            c = ((row[0] >> bit) & 1) | (((row[1] >> bit) & 1) << 1) | \
                (((row[2] >> bit) & 1) << 2) | (((row[3] >> bit) & 1) << 3)
            pixels.append(palette[pal * 16 + c])
    return pixels, palette


def rgb(col):
    r, g, b = (col >> 1) & 7, (col >> 5) & 7, (col >> 9) & 7
    return (r * 255 // 7, g * 255 // 7, b * 255 // 7)


def write_png(path, pixels):
    raw = bytearray()
    for y in range(H):
        raw.append(0)
        for x in range(W):
            raw += bytes(rgb(pixels[y * W + x]))

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + \
            struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw)))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

def check_rom(data, name):
    assert len(data) == ROM_SIZE, "%s: expected a 1 MiB ROM, got %d bytes" % (name, len(data))
    assert u32be(data, 0) == STACK_TOP, "%s: bad initial stack 0x%08x" % (name, u32be(data, 0))
    assert u32be(data, 4) == ENTRY, "%s: bad reset vector 0x%08x" % (name, u32be(data, 4))
    for i in range(2, 64):
        assert u32be(data, i * 4) == SPIN, "%s: vector %d does not point at the spin handler" % (name, i)
    assert data[0x100:0x110] == b"SEGA MEGA DRIVE ", "%s: missing SEGA header" % name
    assert u32be(data, 0x1A0) == 0, "%s: bad ROM start" % name
    assert u32be(data, 0x1A4) == ROM_SIZE - 1, "%s: bad ROM end" % name
    assert u32be(data, 0x1A8) == RAM_BASE, "%s: bad RAM start" % name
    assert u32be(data, 0x1AC) == 0x00FFFFFF, "%s: bad RAM end" % name
    total = sum(struct.unpack_from(">H", data, i)[0] for i in range(0x200, len(data), 2))
    assert (total & 0xFFFF) == u16be(data, 0x18E), "%s: header checksum mismatch" % name
    assert data[SPIN:SPIN + 2] == b"\x60\xFE", "%s: spin handler is not bra.s -2" % name
    # Startup stub: copy from ROM entry to work RAM, then jump into the copy.
    assert u16be(data, ENTRY) == 0x41F9, "%s: stub does not start with lea" % name
    assert u32be(data, ENTRY + 2) == ENTRY, "%s: stub copies from the wrong address" % name
    assert u16be(data, ENTRY + 6) == 0x43F9, "%s: stub does not load the RAM base" % name
    assert u32be(data, ENTRY + 8) == RAM_BASE, "%s: stub does not copy to work RAM" % name


def build_runner(td):
    runner = os.path.join(td, "m68k_run")
    r = subprocess.run(["cc", "-O2", "-std=c99", RUNNER_SRC, "-o", runner],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return None
    return runner


def run_rom(runner, rom, dump):
    r = subprocess.run([runner, rom, dump], capture_output=True, text=True, timeout=600)
    assert r.returncode == 0, "68k runner failed: %s%s" % (r.stdout, r.stderr)
    with open(dump, "rb") as f:
        return f.read()


def test_hello(td, runner):
    print("\n=== Genesis cartridge layout ===")
    rom = os.path.join(td, "hello.md")
    r = build(HELLO, rom)
    assert r.returncode == 0, "Genesis build failed: %s" % r.stderr
    data = open(rom, "rb").read()
    check_rom(data, "hello.md")
    print("  [PASS] 68000 vectors, SEGA header, checksum and RAM copy stub")

    print("\n=== Genesis bring-up ROM on the 68000 runner ===")
    if not runner:
        print("  [SKIP] no host C compiler for the 68k runner")
        return
    dump = run_rom(runner, rom, os.path.join(td, "hello.vdp"))
    pixels, palette = vdp_render(dump)
    assert palette == [gen_color(i) for i in range(16)], "unexpected CRAM palette: %r" % (palette,)
    for cx in range(32):
        col = rgb(palette[cx & 15])
        for x in (cx * 8, cx * 8 + 7):
            assert rgb(pixels[10 * W + x]) == col, "bar %d is the wrong colour at x=%d" % (cx, x)
    print("  [PASS] 16-entry palette and 32 colour bars rendered from VRAM")


def test_mandel(td, runner):
    print("\n=== Mandelbrot example ===")
    rom = os.path.join(td, "mandel.md")
    r = build(EXAMPLE, rom)
    assert r.returncode == 0, "Mandelbrot build failed: %s" % r.stderr
    check_rom(open(rom, "rb").read(), "mandel.md")
    if not runner:
        print("  [SKIP] no host C compiler for the 68k runner")
        return
    dump = run_rom(runner, rom, os.path.join(td, "mandel.vdp"))
    pixels, palette = vdp_render(dump)
    assert palette[0] == 0, "the interior colour is not black"
    black = sum(1 for p in pixels if p == 0)
    frac = black / float(W * H)
    assert 0.10 < frac < 0.60, "implausible black fraction %.2f" % frac
    assert len(set(pixels)) >= 10, "only %d distinct colours" % len(set(pixels))
    # (-1.03, 0.19) is inside the period-2 bulb; the top-left corner escapes.
    assert pixels[112 * W + 100] == 0, "a point inside the set is not black"
    assert pixels[0] != 0, "the top-left corner should escape"
    if os.environ.get("GENESIS_PNG"):
        write_png(os.environ["GENESIS_PNG"], pixels)
    print("  [PASS] 256x224 Mandelbrot: %.0f%% interior, %d colours"
          % (frac * 100, len(set(pixels))))


def test_globals(td, runner):
    print("\n=== Globals in work RAM ===")
    src = os.path.join(td, "globals.c")
    open(src, "w").write(
        "int g_init = 1234;\n"
        "int g_zero[16];\n"
        "int main(void) {\n"
        "    g_zero[7] = 3;\n"
        "    return g_init + g_zero[0] + g_zero[7];\n"
        "}\n")
    rom = os.path.join(td, "globals.md")
    r = build(src, rom)
    assert r.returncode == 0, "globals build failed: %s" % r.stderr
    check_rom(open(rom, "rb").read(), "globals.md")
    if not runner:
        print("  [SKIP] no host C compiler for the 68k runner")
        return
    r = subprocess.run([runner, rom], capture_output=True, text=True, timeout=600)
    assert "EXIT=1237" in r.stdout, "initialized/zero globals came back wrong: %s" % r.stdout
    print("  [PASS] initialized global 1234 + zero-initialized array in RAM")


def test_rejections(td):
    print("\n=== Genesis target limits ===")
    rom = os.path.join(td, "x.md")
    r = run([CF, "--arch=genesis", "-c", "-o", os.path.join(td, "x.o"), HELLO])
    assert r.returncode != 0, "object output should be rejected"
    assert "bare-metal" in r.stderr, "unexpected diagnostic: %s" % r.stderr
    print("  [PASS] object output rejected: %s" % r.stderr.strip().splitlines()[0])

    big = os.path.join(td, "big.c")
    open(big, "w").write("int huge[20000];\nint main(void) { return huge[0]; }\n")
    r = build(big, rom)
    assert r.returncode != 0, "an oversized image should be rejected"
    assert "does not fit in work RAM" in r.stderr, "unexpected diagnostic: %s" % r.stderr
    print("  [PASS] oversized image rejected: %s" % r.stderr.strip())


def main():
    with tempfile.TemporaryDirectory() as td:
        runner = build_runner(td)
        test_hello(td, runner)
        test_mandel(td, runner)
        test_globals(td, runner)
        test_rejections(td)
    print("\n[GENESIS] all checks passed.")


if __name__ == "__main__":
    main()
