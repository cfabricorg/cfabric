#!/usr/bin/env python3
""".nes (iNES cartridge) output tests.

Checks the iNES header, the interrupt vectors and, by running the PRG on the
in-tree 6502 runner with PPU-port capture, the nametable, palette and CHR tiles
written by the Mandelbrot example against a Python model of the algorithm.
"""
import os
import subprocess
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
RUNNER_C = os.path.join(ROOT, "tests", "backends", "6502", "m6502_run.c")
EXAMPLE = os.path.join(ROOT, "examples", "mandelbrot_6502_nes.c")

MAX_ITER = 24
TILES_X = 18
TILES_Y = 14
NT_ROWS = 8
NT_COLS = 7


def i16(v):
    return ((v + 32768) & 0xFFFF) - 32768


def mandel(cx, cy):
    zx = zy = 0
    it = 0
    while it < MAX_ITER:
        if zx > 127 or zx < -127 or zy > 127 or zy < -127:
            break
        zx2 = i16(zx * zx) >> 6
        zy2 = i16(zy * zy) >> 6
        if zx2 + zy2 > 256:
            break
        nzx = zx2 - zy2 + cx
        zy = i16((zx * zy) >> 5) + cy
        zx = nzx
        it += 1
    return it


def expected_tile(tile_index):
    """16 bytes: 8 rows of plane 0 then 8 rows of plane 1."""
    ty, tx = divmod(tile_index, TILES_X)
    lo = []
    hi = []
    for py in range(8):
        cy = -70 + (((ty * 8 + py) * 5) >> 2)
        l = h = 0
        for px in range(8):
            cx = -134 + (((tx * 8 + px) * 5) >> 2)
            it = mandel(cx, cy)
            shade = 3 if it == MAX_ITER else (it >> 1) & 3
            bit = 1 << (7 - px)
            if shade & 1:
                l |= bit
            if shade & 2:
                h |= bit
        lo.append(l)
        hi.append(h)
    return bytes(lo + hi)


def main():
    assert os.path.exists(CFABRIC), f"build cfabric first: {CFABRIC}"
    with tempfile.TemporaryDirectory() as td:
        runner = os.path.join(td, "m6502_run")
        subprocess.check_call(["cc", "-O2", "-std=c99", RUNNER_C, "-o", runner])
        rom = os.path.join(td, "mandel.nes")
        subprocess.check_call([CFABRIC, "--arch=6502", "-o", rom, EXAMPLE])

        data = open(rom, "rb").read()
        assert data[:4] == b"NES\x1a", data[:4]
        assert data[4] == 2, "expected two 16K PRG banks"
        assert data[5] == 0, "expected CHR-RAM"
        assert (data[6] >> 4) == 0, "expected mapper 0"
        prg = data[16:16 + 32768]
        reset = prg[0x7FFC] | prg[0x7FFD] << 8
        nmi = prg[0x7FFA] | prg[0x7FFB] << 8
        irq = prg[0x7FFE] | prg[0x7FFF] << 8
        assert reset == 0x8000, hex(reset)
        assert nmi == irq, (nmi, irq)
        assert prg[nmi - 0x8000] == 0x40, "NMI/IRQ must point at an RTI"

        ppu_path = os.path.join(td, "ppu.bin")
        mem_path = os.path.join(td, "mem.bin")
        subprocess.check_output([runner, rom, "--max-steps", "4000000000",
                                 f"--dump-ppu={ppu_path}",
                                 f"--dump-mem=0x2000,0x10,{mem_path}"],
                                stderr=subprocess.DEVNULL)
        ppu = open(ppu_path, "rb").read()
        mem = open(mem_path, "rb").read()
        assert len(ppu) == 0x4000

        assert mem[0x00] == 0x00 and mem[0x01] == 0x0A, (mem[0], mem[1])
        assert ppu[0x3F00:0x3F04] == bytes([0x0F, 0x00, 0x10, 0x30]), ppu[0x3F00:0x3F04]

        for row in range(30):
            for col in range(32):
                t = ppu[0x2000 + row * 32 + col]
                if NT_ROWS <= row < NT_ROWS + TILES_Y and NT_COLS <= col < NT_COLS + TILES_X:
                    want = (row - NT_ROWS) * TILES_X + (col - NT_COLS)
                else:
                    want = 255
                assert t == want, f"nametable ({col},{row}): got {t}, want {want}"
        assert not any(ppu[0x23C0:0x2400]), "attribute table must be palette 0"

        assert not any(ppu[255 * 16:256 * 16]), "border tile must be colour 0"
        for t in range(TILES_X * TILES_Y):
            got = ppu[t * 16:t * 16 + 16]
            want = expected_tile(t)
            assert got == want, f"tile {t}: got {got.hex()}, want {want.hex()}"

        print("test_6502_nes: iNES header, vectors, nametable, palette and 252 CHR "
              "tiles match the reference (PASS)")


if __name__ == "__main__":
    main()
