#!/usr/bin/env python3
"""Amstrad CPC 464/664 output tests: .DSK (AMSDOS) and .SNA (CPCEMU).

Compiles examples/mandelbrot_cpc.c for both containers, validates their
structure, executes both images on the minimal Z80 runner and compares the
resulting Mode 1 frame buffer against a reference implementation.
"""
import os
import struct
import subprocess
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
EXAMPLE = os.path.join(ROOT, "examples", "mandelbrot_cpc.c")
RUNNER_C = os.path.join(ROOT, "tests", "backends", "z80", "z80_bdos_run.c")

TRACK_SIZE = 256 + 9 * 512


def parse_dsk(path):
    data = open(path, "rb").read()
    assert data[:34] == b"MV - CPCEMU Disk-File\r\nDisk-Info\r\n", "bad DSK magic"
    tracks, sides = data[0x30], data[0x31]
    track_size = struct.unpack("<H", data[0x32:0x34])[0]
    assert (tracks, sides, track_size) == (40, 1, TRACK_SIZE), (tracks, sides, track_size)

    disk = bytearray()
    for t in range(tracks):
        off = 256 + t * track_size
        th = data[off:off + 256]
        assert th[:12] == b"Track-Info\r\n", "bad track header"
        assert th[0x10] == t and th[0x11] == 0
        assert th[0x14] == 2 and th[0x15] == 9
        for s in range(9):
            sd = th[0x18 + s * 8:0x20 + s * 8]
            assert sd[0] == t and sd[1] == 0 and sd[2] == 0xC1 + s and sd[3] == 2
            assert sd[6] == 0 and sd[7] == 2
        disk += data[off + 256:off + track_size]
    return disk


def parse_amsdos(disk):
    entry = disk[0:32]
    assert entry[0] == 0
    assert entry[1:12] == b"MANDEL  BIN"
    assert entry[12] == 0                    # first extent
    assert entry[15] > 0                    # records in extent
    blocks = [b for b in entry[16:32] if b]
    assert blocks and blocks[0] == 2, blocks
    assert blocks == list(range(2, 2 + len(blocks))), blocks

    hdr = disk[0x800:0x880]
    assert hdr[1:12] == b"MANDEL  BIN"
    assert hdr[0x12] == 2                   # binary
    assert (hdr[0x15] | hdr[0x16] << 8) == 0x4000
    assert (hdr[0x1A] | hdr[0x1B] << 8) == 0x4000
    length = hdr[0x18] | hdr[0x19] << 8
    cksum = hdr[0x43] | hdr[0x44] << 8
    assert cksum == sum(hdr[:0x43]) & 0xFFFF
    payload = bytes(disk[0x880:0x880 + length])
    return hdr, payload


def parse_sna(path):
    data = open(path, "rb").read()
    assert len(data) == 0x10100, len(data)
    hdr, ram = data[:0x100], data[0x100:]
    assert hdr[:8] == b"MV - SNA"
    assert (hdr[0x21] | hdr[0x22] << 8) == 0xBFF0
    assert (hdr[0x23] | hdr[0x24] << 8) == 0x4000
    assert hdr[0x25] == 1                    # IM 1
    assert hdr[0x40] == 0x89                 # mode 1, upper ROM off
    assert hdr[0x43 + 12] == 0x30            # CRTC start high = 0x3000 -> &C000
    assert hdr[0x43 + 13] == 0x00
    assert (hdr[0x6B] | hdr[0x6C] << 8) == 64
    assert hdr[0x2F] == 20 and hdr[0x2F + 1] == 11
    assert hdr[0x2F + 2] == 12 and hdr[0x2F + 3] == 10
    return hdr, ram


MAX_ITER = 16


def mandel(cx, cy):
    x = y = 0
    for i in range(MAX_ITER):
        if x > 128 or x < -128 or y > 128 or y < -128:
            return i
        xx = (x * x) >> 6
        yy = (y * y) >> 6
        if xx + yy > 256:
            return i
        xy = (x * y) >> 5
        x = xx - yy + cx
        y = xy + cy
    return MAX_ITER


def reference(vram):
    """Check the Mode 1 pixels against the C algorithm and the CPC packing."""
    def line_off(y):
        return (y >> 3) * 80 + (y & 7) * 0x800

    bad = 0
    for y in range(100):
        line = line_off(y)
        cy = -62 + ((y * 5) >> 3)
        for bx in range(80):
            b = vram[line + bx]
            for p in range(4):
                got = (1 if b & (0x80 >> p) else 0) | (2 if b & (0x08 >> p) else 0)
                x = (bx << 2) + p
                cx = -132 + ((x * 5) >> 3)
                it = mandel(cx, cy)
                exp = 0 if it >= MAX_ITER else 1 + (it % 3)
                if got != exp:
                    bad += 1
    assert bad == 0, f"{bad} pixels differ from the reference"
    for y in range(100, 200):
        assert vram[line_off(y):line_off(y) + 80] == vram[line_off(199 - y):line_off(199 - y) + 80]
    assert len(set(vram)) > 8, "frame buffer is uniform/empty"


def main():
    assert os.path.exists(CFABRIC), f"build cfabric first: {CFABRIC}"
    with tempfile.TemporaryDirectory() as td:
        for ext, size in (("rom", 20000), ("sna", 35000), ("dsk", 50000)):
            path = os.path.join(td, "oversize." + ext)
            src = '#include <stdio.h>\nint main(void){puts("' + "a" * size + '");return 0;}'
            r = subprocess.run([CFABRIC, "--arch=z80", "-o", path, "-"],
                               input=src, text=True, capture_output=True)
            assert r.returncode == 1 and not os.path.exists(path), (ext, r.stderr)
        runner = os.path.join(td, "z80_bdos_run")
        subprocess.check_call(["cc", "-O2", "-std=c99", RUNNER_C, "-o", runner])

        dsk = os.path.join(td, "mandel.dsk")
        sna = os.path.join(td, "mandel.sna")
        subprocess.check_call([CFABRIC, "--cpc", "-o", dsk, EXAMPLE])
        subprocess.check_call([CFABRIC, "--cpc", "-o", sna, EXAMPLE])

        disk = parse_dsk(dsk)
        amsdos, payload = parse_amsdos(disk)
        print(f"test_z80_cpc [dsk]: AMSDOS MANDEL.BIN load=&4000 len={len(payload)} (PASS)")

        hdr, ram = parse_sna(sna)
        assert ram[0x4000:0x4010] == payload[:16], "SNA stub differs from DSK stub"
        assert ram[0x4010:0x4010 + len(payload) - 16] == payload[16:], "SNA code differs from DSK code"
        print("test_z80_cpc [sna]: header, stub and code match the DSK (PASS)")

        payload_path = os.path.join(td, "payload.bin")
        open(payload_path, "wb").write(payload)

        def run_cpc(args):
            lines = subprocess.check_output(args).decode().splitlines()
            assert lines[-1] == "HL=0", lines
            assert lines[-2] == "GA=89 INKS=20,11,12,10,20", lines
            return lines

        vram_dsk = os.path.join(td, "vram_dsk.bin")
        run_cpc([runner, "--cpc", payload_path, vram_dsk])
        reference(open(vram_dsk, "rb").read())
        print("test_z80_cpc [dsk]: 320x200 Mode 1 frame buffer matches reference (PASS)")

        vram_sna = os.path.join(td, "vram_sna.bin")
        run_cpc([runner, "--cpc-sna", sna, vram_sna])
        assert open(vram_dsk, "rb").read() == open(vram_sna, "rb").read()
        print("test_z80_cpc [sna]: renders the same frame buffer as the DSK (PASS)")

        print("test_z80_cpc: 4/4 tests passed")


if __name__ == "__main__":
    main()
