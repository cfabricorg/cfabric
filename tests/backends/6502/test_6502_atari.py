#!/usr/bin/env python3
""".xex (Atari DOS 2.0S executable) output tests.

Checks the segment layout and run address of the .xex container, then runs the
binary on the in-tree 6502 runner: first a tiny program that writes known
bytes to the ANTIC screen and calls putchar, then the Mandelbrot example to
check that a non-trivial frame buffer is produced and matches the intended
Q6 fixed-point algorithm.
"""
import os
import subprocess
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
RUNNER_C = os.path.join(ROOT, "tests", "backends", "6502", "m6502_run.c")
EXAMPLE = os.path.join(ROOT, "examples", "mandelbrot_6502_atari800.c")

CODE_BASE = 0x2000
STUB_SIZE = 32
SCREEN = 0x5200
SCREEN_SIZE = 0x1E00
MAX_ITER = 32


def parse_xex(path):
    data = open(path, "rb").read()
    assert data[:2] == b"\xff\xff", data[:2]
    off = 2
    segments = []
    run = None
    while off < len(data):
        start = data[off] | data[off + 1] << 8
        end = data[off + 2] | data[off + 3] << 8
        assert end >= start, (start, end)
        body = data[off + 4:off + 4 + end - start + 1]
        assert len(body) == end - start + 1, "truncated segment"
        segments.append((start, body))
        if start == 0x02E0:
            run = body[0] | body[1] << 8
        off += 4 + end - start + 1
    assert off == len(data), "trailing bytes after last segment"
    return segments, run


def compile_xex(td, src, name):
    c = os.path.join(td, name + ".c")
    xex = os.path.join(td, name + ".xex")
    open(c, "w").write(src)
    subprocess.check_call([CFABRIC, "--arch=6502", "-o", xex, c])
    return xex


def run_xex(runner, xex, max_steps, dump_addr, dump_len):
    dump = os.path.join(os.path.dirname(xex), "dump.bin")
    subprocess.check_output([runner, xex, "--max-steps", str(max_steps),
                             f"--dump-mem=0x{dump_addr:X},0x{dump_len:X},{dump}"],
                            stderr=subprocess.DEVNULL)
    return open(dump, "rb").read()


def i16(v):
    return ((v + 32768) & 0xFFFF) - 32768


def mandel_iter(cx, cy):
    x = y = 0
    it = 0
    while it < MAX_ITER:
        if x > 128 or x < -128 or y > 128 or y < -128:
            break
        xx = i16(x * x) >> 6
        yy = i16(y * y) >> 6
        if xx + yy > 256:
            break
        xy = i16(x * y) >> 5
        x = i16(xx - yy + cx)
        y = i16(xy + cy)
        it += 1
    return it


def main():
    assert os.path.exists(CFABRIC), f"build cfabric first: {CFABRIC}"
    with tempfile.TemporaryDirectory() as td:
        runner = os.path.join(td, "m6502_run")
        subprocess.check_call(["cc", "-O2", "-std=c99", RUNNER_C, "-o", runner])

        pattern = """
int putchar(int c);
int main(void) {
    volatile unsigned char *p = (volatile unsigned char *)0x5200;
    p[0] = 0x12; p[319] = 0x34; p[320] = 0x56;
    putchar('H');
    return 0;
}
"""
        xex = compile_xex(td, pattern, "pattern")
        segments, run = parse_xex(xex)
        assert run is not None and run == CODE_BASE - STUB_SIZE, (run,)
        assert segments[0][0] == run, segments[0][0]
        assert any(s == 0x02E0 for s, _ in segments), "missing run-address segment"

        mem = run_xex(runner, xex, 1000000, 0, 0x400)
        assert mem[0x8E] == ord("H"), "putchar did not buffer the character at $8E"
        assert mem[0x0342] == 0x0B, "putchar did not set ICCOM to PUTCHR"
        assert mem[0x0344] == 0x8E, "putchar did not point ICBAL at the buffer"

        screen = run_xex(runner, xex, 1000000, SCREEN, 0x400)
        assert screen[0] == 0x12 and screen[319] == 0x34 and screen[320] == 0x56, screen[:4]
        print("test_6502_atari [xex]: segment layout, run address, screen writes and "
              "putchar (PASS)")

        xex = compile_xex(td, open(EXAMPLE).read(), "mandel")
        screen = run_xex(runner, xex, 5000000000, SCREEN, SCREEN_SIZE)
        assert len(screen) == SCREEN_SIZE
        assert len(set(screen)) > 8, "Mode 8 frame buffer is uniform/empty"
        assert any(screen[:40]), "first Mode 8 scanline was not written"
        for y in range(0, 192, 17):
            cy = -60 + ((y * 5) >> 3)
            for x in range(0, 320, 19):
                cx = -150 + ((x * 5) >> 3)
                it = mandel_iter(cx, cy)
                want = 1 if (it == MAX_ITER or ((it >> 1) & 1) == 0) else 0
                base = (y >> 3) * 320 + (y & 7) * 40
                got = (screen[base + (x >> 3)] >> (7 - (x & 7))) & 1
                assert got == want, f"pixel ({x},{y}): got {got}, want {want} (iter {it})"
        print("test_6502_atari [run]: Mode 8 Mandelbrot frame buffer matches the "
              "Q6 reference (PASS)")

        print("test_6502_atari: 2/2 tests passed")


if __name__ == "__main__":
    main()
