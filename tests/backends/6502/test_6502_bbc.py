#!/usr/bin/env python3
"""BBC Micro .ssd output tests: AcDFS catalog and 6502 execution.

The full Mode 5 Mandelbrot is verified in MAME for the README image.  This
test checks the disk catalog, extracts the binary and runs it on the in-tree
6502 runner, first with a tiny program that writes known bytes to the screen,
then with the Mandelbrot to check that a non-trivial frame buffer is produced.
"""
import os
import subprocess
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
RUNNER_C = os.path.join(ROOT, "tests", "backends", "6502", "m6502_run.c")
EXAMPLE = os.path.join(ROOT, "examples", "mandelbrot_6502_bbc.c")

SSD_SIZE = 80 * 10 * 256
SCREEN = 0x5800
SCREEN_SIZE = 0x2800


def parse_ssd(path):
    data = open(path, "rb").read()
    assert len(data) == SSD_SIZE, len(data)
    c0, c1 = data[:256], data[256:512]
    title = (c0[:8] + c1[:4]).rstrip(b"\0")
    assert title == b"CFABRIC", title
    assert c1[5] == 2 * 8                    # two catalog entries
    assert (c1[6] >> 4) & 3 == 2             # boot option RUN
    assert (c1[7] | ((c1[6] & 3) << 8)) == 800
    files = {}
    for i in range(2):
        e1 = c0[8 + i * 8:16 + i * 8]
        e2 = c1[8 + i * 8:16 + i * 8]
        name = e1[:7].decode().strip()
        assert e1[7] == ord("$")
        load = e2[0] | e2[1] << 8
        ex = e2[2] | e2[3] << 8
        ln = e2[4] | e2[5] << 8
        start = e2[7] | ((e2[6] & 3) << 8)
        assert load == ex == 0x1900
        files[name] = data[start * 256:start * 256 + ln]
    assert set(files) == {"!BOOT", "MANDEL"}, files
    assert files["!BOOT"] == files["MANDEL"]
    return files["MANDEL"]


def compile_ssd(td, src, name):
    c = os.path.join(td, name + ".c")
    ssd = os.path.join(td, name + ".ssd")
    open(c, "w").write(src)
    subprocess.check_call([CFABRIC, "--arch=6502", "-o", ssd, c])
    return parse_ssd(ssd)


def run_bbc(runner, td, binary, max_steps):
    bin_path = os.path.join(td, "prog.bin")
    vram = os.path.join(td, "vram.bin")
    open(bin_path, "wb").write(binary)
    subprocess.check_output([runner, bin_path, "--bbc", "--max-steps", str(max_steps),
                             "--dump-vram", vram], stderr=subprocess.DEVNULL)
    return open(vram, "rb").read()


def main():
    assert os.path.exists(CFABRIC), f"build cfabric first: {CFABRIC}"
    with tempfile.TemporaryDirectory() as td:
        runner = os.path.join(td, "m6502_run")
        subprocess.check_call(["cc", "-O2", "-std=c99", RUNNER_C, "-o", runner])

        pattern = """
int main(void) {
    volatile unsigned char *p = (volatile unsigned char *)0x5800;
    p[0] = 0x12; p[319] = 0x34; p[320] = 0x56;
    return 0;
}
"""
        binary = compile_ssd(td, pattern, "pattern")
        vram = run_bbc(runner, td, binary, 1000000)
        assert len(vram) == SCREEN_SIZE
        assert vram[0] == 0x12 and vram[319] == 0x34 and vram[320] == 0x56, vram[:4]
        print("test_6502_bbc [ssd]: catalog, !BOOT/MANDEL entries and screen writes (PASS)")

        binary = compile_ssd(td, open(EXAMPLE).read(), "mandel")
        vram = run_bbc(runner, td, binary, 200000000)
        assert len(set(vram)) > 8, "Mode 5 frame buffer is uniform/empty"
        assert any(vram[:40]), "first Mode 5 cell row was not written"
        print("test_6502_bbc [run]: Mode 5 Mandelbrot frame buffer produced (PASS)")

        print("test_6502_bbc: 2/2 tests passed")


if __name__ == "__main__":
    main()
