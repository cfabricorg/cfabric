#!/usr/bin/env python3
"""MSX2 (V9938) output tests: 16 KB cartridge .ROM and MSX-DOS FAT12 .DSK.

The full SCREEN 5 frame is verified visually in MAME (see the README image);
this test checks the ROM header/stub, the FAT12 disk contents, and that the
in-tree Z80 runner executes the ROM and writes a non-trivial VDP frame buffer.
"""
import os
import struct
import subprocess
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
EXAMPLE = os.path.join(ROOT, "examples", "mandelbrot_msx2.c")
RUNNER_C = os.path.join(ROOT, "tests", "backends", "z80", "z80_bdos_run.c")

ROM_SIZE = 16384
DSK_SIZE = 720 * 1024


def parse_rom(data):
    assert len(data) == ROM_SIZE, len(data)
    assert data[0:2] == b"AB"
    assert (data[2] | data[3] << 8) == 0x400A
    stub = data[0x0A:0x12]
    assert stub[0] == 0xF3                       # DI
    assert stub[1:4] == bytes([0x31, 0x80, 0xF3])  # LD SP,0xF380
    assert stub[4] == 0xCD                       # CALL main
    target = stub[5] | stub[6] << 8
    assert stub[7] == 0x76                       # HALT
    assert 0x4012 <= target < 0x4000 + ROM_SIZE, hex(target)
    return target


def fat12_get(fat, cluster):
    off = cluster + cluster // 2
    if cluster & 1:
        return ((fat[off] >> 4) | (fat[off + 1] << 4)) & 0xFFF
    return (fat[off] | ((fat[off + 1] & 0x0F) << 8)) & 0xFFF


def parse_dsk(data, plain_com):
    assert len(data) == DSK_SIZE, len(data)
    assert data[0:3] == b"\xEB\x3C\x90"
    assert data[3:11] == b"MSX-DOS "
    assert struct.unpack("<H", data[0x0B:0x0D])[0] == 512
    assert data[0x0D] == 2                        # sectors per cluster
    assert struct.unpack("<H", data[0x0E:0x10])[0] == 1
    assert data[0x10] == 2                        # FATs
    assert struct.unpack("<H", data[0x11:0x13])[0] == 112
    assert struct.unpack("<H", data[0x13:0x15])[0] == 1440
    assert data[0x15] == 0xF9
    assert struct.unpack("<H", data[0x16:0x18])[0] == 9
    assert struct.unpack("<H", data[0x18:0x1A])[0] == 9
    assert struct.unpack("<H", data[0x1A:0x1C])[0] == 2
    assert data[0x1FE:0x200] == b"\x55\xAA"

    fat = data[512:512 + 9 * 512]
    assert fat[0:3] == b"\xF9\xFF\xFF"
    root = data[19 * 512:19 * 512 + 112 * 32]
    entry = root[0:32]
    assert entry[0:11] == b"MANDEL  COM"
    assert entry[11] == 0x20
    cluster = entry[26] | entry[27] << 8
    size = struct.unpack("<I", entry[28:32])[0]
    assert cluster == 2
    assert size > 0

    out = bytearray()
    while cluster and cluster < 0xFF8:
        out += data[(26 + (cluster - 2) * 2) * 512:(26 + (cluster - 1) * 2) * 512]
        cluster = fat12_get(fat, cluster)
    out = bytes(out[:size])
    assert out == plain_com, "COM extracted from DSK differs from the compiler output"
    return size


def main():
    assert os.path.exists(CFABRIC), f"build cfabric first: {CFABRIC}"
    with tempfile.TemporaryDirectory() as td:
        rom = os.path.join(td, "mandel.rom")
        dsk = os.path.join(td, "mandel.dsk")
        com = os.path.join(td, "mandel.com")
        subprocess.check_call([CFABRIC, "--msx2", "-o", rom, EXAMPLE])
        subprocess.check_call([CFABRIC, "--msx2", "-o", dsk, EXAMPLE])
        subprocess.check_call([CFABRIC, "--msx2", "-o", com, EXAMPLE])

        target = parse_rom(open(rom, "rb").read())
        print(f"test_z80_msx2 [rom]: AB header, INIT=&400A, stub calls &{target:04X} (PASS)")

        size = parse_dsk(open(dsk, "rb").read(), open(com, "rb").read())
        print(f"test_z80_msx2 [dsk]: FAT12 MANDEL.COM {size} bytes matches .com (PASS)")

        tiny = os.path.join(td, "tiny.c")
        with open(tiny, "w") as f:
            f.write("int main(void){return 42;}")
        for path in (dsk, com):
            subprocess.check_call([CFABRIC, "--msx2", "-o", path, tiny])
        parse_dsk(open(dsk, "rb").read(), open(com, "rb").read())
        print("test_z80_msx2 [dsk]: optimized COM matches disk payload (PASS)")

        runner = os.path.join(td, "z80_bdos_run")
        subprocess.check_call(["cc", "-O2", "-std=c99", RUNNER_C, "-o", runner])
        vram_path = os.path.join(td, "vram.bin")
        out = subprocess.check_output([runner, "--msx2", rom, vram_path]).decode().splitlines()
        assert out[-1] == "HL=0", out
        assert out[-2].startswith("PAL="), out
        pal = out[-2][4:]
        assert len(pal) == 64 and pal[0:4] == "0000" and pal != "0" * 64, pal

        vram = open(vram_path, "rb").read()
        assert len(vram) == 0x20000
        bitmap = vram[:0x6A00]
        assert len(set(bitmap)) > 8, "SCREEN 5 bitmap is uniform/empty"
        assert any(bitmap[:128]), "first SCREEN 5 line was not written"
        print("test_z80_msx2 [run]: V9938 palette and SCREEN 5 bitmap written (PASS)")

        print("test_z80_msx2: 4/4 tests passed")


if __name__ == "__main__":
    main()
