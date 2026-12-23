#!/usr/bin/env python3
"""Sega Saturn (SH-2) target tests.

Builds the Mandelbrot example into a Saturn disc image (.iso) and a boot ROM
cartridge (.ss), and checks the boot structure the Saturn boot ROM relies on:
the system ID, the IP fields, the ISO9660 layout and the AIP / first-read
program.  Pixel output needs a Saturn emulator, so it is not checked here;
the SH-2 code itself is covered by tests/test_sh2_qemu.py under QEMU.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
EXAMPLE = os.path.join(ROOT, "examples", "mandelbrot_saturn.c")
QEMU = shutil.which("qemu-sh4eb")

CD_IP_BASE = 0x06002000
CD_AIP_BASE = 0x06003000
CD_PROG_BASE = 0x06010000
CART_IP_BASE = 0x06010000
CART_AIP_BASE = 0x06011000
STUB_LEN = 32


def run(cmd, timeout=120):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def check_ip_fields(data, ip_base):
    assert data[0:16] == b"SEGA SEGASATURN ", "missing Saturn hardware ID"
    title = data[0x60:0xE0].decode("latin-1")
    assert "CFABRIC" in title, f"unexpected title {title!r}"
    ip_size = struct.unpack_from(">I", data, 0xE0)[0]
    start = struct.unpack_from(">I", data, 0xE4)[0]
    first = struct.unpack_from(">I", data, 0xF0)[0]
    assert 0x1000 <= ip_size <= 0x8000, f"IP size 0x{ip_size:x} outside 0x1000..0x8000"
    assert ip_base <= start < ip_base + ip_size, \
        f"start address 0x{start:x} outside IP range 0x{ip_base:x}+0x{ip_size:x}"
    return title, ip_size, start, first


def check_iso(data):
    title, ip_size, start, first = check_ip_fields(data, CD_IP_BASE)
    assert start == CD_AIP_BASE, f"unexpected AIP address 0x{start:x}"
    assert first == CD_PROG_BASE, f"unexpected 1st read address 0x{first:x}"
    print(f"  [PASS] system ID: {title.strip()}")
    print(f"  [PASS] IP size 0x{ip_size:x}, AIP 0x{start:x}, 1st read 0x{first:x}")

    # AIP: the startup stub (stack, init, main).
    aip = data[0x1000:0x1000 + STUB_LEN]
    assert aip[0:2] == b"\xDF\x04", "AIP does not start with mov.l @(4,PC),r15"
    assert struct.unpack(">I", aip[20:24])[0] == 0x060F0000, "unexpected stack top"
    main_addr = struct.unpack(">I", aip[28:32])[0]
    assert CD_AIP_BASE + STUB_LEN <= main_addr < CD_IP_BASE + ip_size, \
        f"main address 0x{main_addr:x} outside the IP"
    print(f"  [PASS] AIP startup stub (stack 0x060F0000, entry 0x{main_addr:x})")

    # ISO9660: PVD, terminator, path tables, root directory, file.
    total = len(data) // 2048
    pvd = data[16 * 2048:]
    assert pvd[0] == 1 and pvd[1:6] == b"CD001", "missing ISO9660 primary volume descriptor"
    assert struct.unpack_from(">I", pvd, 84)[0] == total, "volume space size mismatch"
    assert struct.unpack_from(">H", pvd, 130)[0] == 2048, "logical block size mismatch"
    term = data[17 * 2048:]
    assert term[0] == 255 and term[1:6] == b"CD001", "missing volume descriptor terminator"
    root = data[20 * 2048:]
    rec = root[68:]   # after "." and ".."
    name_len = rec[32]
    name = rec[33:33 + name_len]
    assert name == b"0.BIN;1", f"unexpected first file name {name!r}"
    extent = struct.unpack_from(">I", rec, 6)[0]
    size = struct.unpack_from(">I", rec, 14)[0]
    assert extent == 21, f"unexpected file extent {extent}"
    first_size = struct.unpack_from(">I", data, 0xF4)[0]
    assert size == first_size, "file size does not match the IP 1st read size"
    print(f"  [PASS] ISO9660: {total} sectors, first file 0.BIN;1 at {extent}")

    # The first file jumps back to the AIP, covering both hand-over paths.
    prog = data[extent * 2048:]
    assert prog[0:2] == b"\xD0\x02", "file stub does not load its literal"
    assert prog[2:4] == b"\x40\x2B", "file stub does not jump through R0"
    assert struct.unpack(">I", prog[12:16])[0] == CD_AIP_BASE, "file stub jumps elsewhere"
    print("  [PASS] first file jumps back to the AIP")


def check_rom_cart(data):
    title, ip_size, start, _ = check_ip_fields(data, CART_IP_BASE)
    assert start == CART_AIP_BASE, f"unexpected AIP address 0x{start:x}"
    print(f"  [PASS] system ID: {title.strip()}")
    print(f"  [PASS] IP size 0x{ip_size:x}, AIP 0x{start:x}")

    aip = data[0x1000:0x1000 + STUB_LEN]
    assert aip[0:2] == b"\xDF\x04", "stub does not start with mov.l @(4,PC),r15"
    assert struct.unpack(">I", aip[20:24])[0] == 0x060F0000, "unexpected stack top"
    main_addr = struct.unpack(">I", aip[28:32])[0]
    assert CART_AIP_BASE + STUB_LEN <= main_addr < CART_IP_BASE + ip_size, \
        f"main address 0x{main_addr:x} outside the IP"
    code = data[0x1000 + STUB_LEN:]
    assert code[0:2] == b"\x2F\xE6", "missing mov.l r14,@-r15 prologue"
    assert code[2:4] == b"\x4F\x22", "missing sts.l pr,@-r15 prologue"
    print(f"  [PASS] program in the AIP (entry 0x{main_addr:x})")

    assert len(data) >= 0x20000 and (len(data) & (len(data) - 1)) == 0, \
        f"ROM size 0x{len(data):x} is not a power-of-two >= 128 KiB"
    print(f"  [PASS] {len(data) // 1024} KiB cartridge ROM")


def test_saturn_images():
    print("\n=== Sega Saturn disc image ===")
    with tempfile.TemporaryDirectory() as td:
        out = os.path.join(td, "mandel.iso")
        r = run([CF, "--arch=saturn", "-o", out, EXAMPLE])
        assert r.returncode == 0, f"Saturn example build failed: {r.stderr}"
        check_iso(open(out, "rb").read())

    print("\n=== Sega Saturn boot ROM cartridge ===")
    with tempfile.TemporaryDirectory() as td:
        out = os.path.join(td, "mandel.ss")
        r = run([CF, "--arch=saturn", "-o", out, EXAMPLE])
        assert r.returncode == 0, f"Saturn example build failed: {r.stderr}"
        check_rom_cart(open(out, "rb").read())

    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "tiny.c")
        open(src, "w").write("int main(void) { return 7; }\n")
        for ext in (".iso", ".ss"):
            out = os.path.join(td, "tiny" + ext)
            r = run([CF, "--arch=sh2", "-o", out, src])
            assert r.returncode == 0, f"SH-2 build failed: {r.stderr}"
            data = open(out, "rb").read()
            assert data[0:16] == b"SEGA SEGASATURN ", f"{ext} output is not a Saturn image"
        print("  [PASS] .iso/.ss output selects the Saturn writer")


def host_cc():
    for name in ("clang", "cc", "gcc"):
        path = shutil.which(name)
        if path:
            return path
    return None


def test_bitmap_render():
    """Runs the example's drawing code in QEMU with the VDP2 registers, VRAM
    and CRAM backed by plain arrays, and compares the resulting bitmap with
    the same code compiled natively."""
    print("\n=== Saturn NBG0 bitmap rendering ===")
    cc = host_cc()
    if not QEMU or not cc:
        print("  [SKIP] qemu-sh4eb or a host C compiler is not installed")
        return
    src = open(EXAMPLE).read()
    src = src.replace('#define VDP2_REG   ((volatile u16 *)0x25F80000u)',
                      'static volatile u16 g_regs[0x100];\n'
                      'static volatile u8 g_vram[512 * 256];\n'
                      'static volatile u16 g_cram[256];\n'
                      '#define VDP2_REG   ((volatile u16 *)g_regs)')
    src = src.replace('((volatile u8 *)0x25E00000u)', '((volatile u8 *)g_vram)')
    src = src.replace('((volatile u16 *)0x25F00000u)', '((volatile u16 *)g_cram)')
    tail = """    for (;;) { }
}"""
    assert tail in src, "unexpected example tail"
    src = src.replace(tail, """    {
        unsigned sum = 0;
        int k;
        for (k = 0; k < BMP_STRIDE * HEIGHT; k++) sum = sum * 31u + VDP2_VRAM[k];
        print_hex(sum);
        print_hex((unsigned)VDP2_REG[R_BGON]);
        print_hex((unsigned)VDP2_REG[R_CHCTLA]);
        print_hex((unsigned)VDP2_REG[R_TVMD]);
    }
    return 0;
}""")
    src = src.replace("int main(void) {", """int putchar(int c);
static void print_hex(unsigned v) {
    int i;
    for (i = 28; i >= 0; i -= 4) {
        unsigned d = (v >> i) & 15u;
        putchar(d < 10u ? (int)('0' + d) : (int)('a' + d - 10u));
    }
    putchar('\\n');
}
int main(void) {""")
    with tempfile.TemporaryDirectory() as td:
        path = os.path.join(td, "render.c")
        open(path, "w").write(src)
        host = os.path.join(td, "render_host")
        elf = os.path.join(td, "render.elf")
        r = run([cc, "-O1", "-std=c99", "-o", host, path])
        assert r.returncode == 0, f"host render build failed: {r.stderr}"
        r = run([CF, "--arch=sh2", "-o", elf, path])
        assert r.returncode == 0, f"SH-2 render build failed: {r.stderr}"
        os.chmod(elf, 0o755)
        ref = run([host]).stdout
        got = run([QEMU, elf]).stdout
        assert got == ref, f"SH-2 bitmap differs from the host:\n  host: {ref!r}\n  sh2:  {got!r}"
        print("  [PASS] the SH-2 bitmap matches the host build")
        print("         " + " ".join(ref.split()))


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)
    test_saturn_images()
    test_bitmap_render()
    print("\n[SATURN] all checks passed.")


if __name__ == "__main__":
    main()
