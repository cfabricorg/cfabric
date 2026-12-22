#!/usr/bin/env python3
""".sfc (SNES LoROM cartridge) output tests.

Checks the internal header, vectors and checksum, then runs the ROM on the
in-tree 65816 runner with PPU-port capture and verifies the reconstructed BG1
image against a Python model of the Mandelbrot example.
"""
import os
import struct
import subprocess
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
RUNNER_C = os.path.join(ROOT, "tests", "backends", "65816", "w65816_run.c")
EXAMPLE = os.path.join(ROOT, "examples", "mandelbrot_65816_snes.c")

HEADER = 0x7FC0
VECTORS = 0x7FE4
ROM_SIZE = 256 * 1024
MAX_ITER = 24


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


def main():
    assert os.path.exists(CFABRIC), f"build cfabric first: {CFABRIC}"
    with tempfile.TemporaryDirectory() as td:
        runner = os.path.join(td, "w65816_run")
        subprocess.check_call(["cc", "-O2", "-std=c99", RUNNER_C, "-o", runner])
        rom_path = os.path.join(td, "mandel.sfc")
        subprocess.check_call([CFABRIC, "--arch=65816", "-o", rom_path, EXAMPLE])

        rom = open(rom_path, "rb").read()
        assert len(rom) == ROM_SIZE, len(rom)

        # Internal header: title, LoROM map mode, 256K, USA.
        assert rom[HEADER:HEADER + 12] == b"CFABRIC SNES", rom[HEADER:HEADER + 21]
        assert rom[HEADER + 0x15] == 0x20, "map mode must be LoROM"
        assert rom[HEADER + 0x17] == 0x08, "ROM size must be 256K"
        assert rom[HEADER + 0x19] == 0x01, "country must be USA"

        # Vectors: RESET -> $8000, every interrupt -> the stub's RTI.
        def vec(off):
            return rom[VECTORS + off] | (rom[VECTORS + off + 1] << 8)
        reset = vec(0x18)
        assert reset == 0x8000, hex(reset)
        rti = vec(0x06)
        for off in (0x00, 0x02, 0x04, 0x0A, 0x10, 0x12, 0x14, 0x16, 0x1A):
            assert vec(off) == rti, (hex(off), hex(vec(off)), hex(rti))
        assert rom[rti - 0x8000] == 0x40, "interrupt target must be an RTI"

        # Checksum: sum of the ROM with the checksum fields zeroed, plus $1FE.
        total = 0
        for i, b in enumerate(rom):
            if HEADER + 0x1C <= i < HEADER + 0x20:
                continue
            total += b
        checksum = (total + 0x1FE) & 0xFFFF
        stored = rom[HEADER + 0x1E] | (rom[HEADER + 0x1F] << 8)
        comp = rom[HEADER + 0x1C] | (rom[HEADER + 0x1D] << 8)
        assert stored == checksum, (hex(stored), hex(checksum))
        assert comp == (checksum ^ 0xFFFF), "checksum complement mismatch"

        vram_path = os.path.join(td, "vram.bin")
        cgram_path = os.path.join(td, "cgram.bin")
        regs_path = os.path.join(td, "regs.bin")
        subprocess.check_output([runner, rom_path, "--max-steps", "12000000000",
                                 f"--dump-vram={vram_path}",
                                 f"--dump-cgram={cgram_path}",
                                 f"--dump-mem=0x2100,0x40,{regs_path}"],
                                stderr=subprocess.DEVNULL)
        vram = open(vram_path, "rb").read()
        cgram = open(cgram_path, "rb").read()
        regs = open(regs_path, "rb").read()
        assert len(vram) == 0x10000

        # Final PPU configuration.
        assert regs[0x00] == 0x0F, "INIDISP must end at full brightness"
        assert regs[0x05] == 0x01, "BGMODE must be mode 1"
        assert regs[0x07] == 0xE0, "BG1SC must place the tilemap at $E000"
        assert regs[0x0B] == 0x00, "BG12NBA must place BG1 tiles at $0000"
        assert regs[0x15] == 0x80, "VMAIN must increment after the high byte"
        assert regs[0x2C] == 0x01, "TM must enable BG1"

        def word(addr):
            return vram[2 * addr] | (vram[2 * addr + 1] << 8)

        # Palette 0 is the black/grey/light-grey/white ramp.
        pal = [cgram[2 * i] | (cgram[2 * i + 1] << 8) for i in range(4)]
        assert pal[0] == 0x0000 and pal[3] == 0x7FFF, [hex(p) for p in pal]

        # The tilemap covers 32x28 entries in order.
        for row in range(28):
            for col in range(32):
                assert word(0x7000 + row * 32 + col) & 0x3FF == row * 32 + col

        # Sample pixels against the reference.
        checked = 0
        for py in range(0, 224, 23):
            cy = -84 + ((py * 3) >> 2)
            for px in range(0, 256, 19):
                cx = -141 + ((px * 3) >> 2)
                it = mandel(cx, cy)
                want = 3 if it == MAX_ITER else (it >> 1) & 3
                tile = word(0x7000 + (py >> 3) * 32 + (px >> 3)) & 0x3FF
                planes = word(tile * 16 + (py & 7) * 2)
                got = ((planes >> 8) >> (7 - (px & 7)) & 1) * 2 + \
                      ((planes & 0xFF) >> (7 - (px & 7)) & 1)
                assert got == want, f"pixel ({px},{py}): got shade {got}, want {want} (iter {it})"
                checked += 1

        print(f"test_65816_snes: LoROM header, vectors, checksum and {checked} BG1 "
              "pixels match the reference (PASS)")


if __name__ == "__main__":
    main()
