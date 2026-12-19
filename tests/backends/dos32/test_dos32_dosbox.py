#!/usr/bin/env python3
"""MS-DOS 32-bit protected-mode target smoke and Game Boy tests under DOSBox.

`cfabric --target=i386-dos` emits a compact MZ .EXE whose real-mode stub
optionally preloads a file or sets VGA, installs a GDT with load-relative
selector bases, switches to 32-bit protected mode, and returns to real mode
for DOS output/termination.  These tests run under DOSBox classic:

  1. MZ header structure and a small program writing the DOS output buffer.
  2. 64-bit integer arithmetic, globals and recursion in protected mode, plus
     the native VGA mode 13h Mandelbrot demo at reduced and full resolution.
  3. examples/c/gameboy/gb_dos.c rendering ROMs (Mandelbrot and dmg-acid2)
     through Mode X page flipping, checking both gb_state_hash() and an
     FNV-1a of the framebuffer against the native host gb_cli for the same
     frame count.  The "vga" option verifies the CRTC start address and all
     four planar planes against the front-page shadow.
  4. Default ROM filename GAME.GB/frame budget, render N, and fast mode.

Uses dummy SDL video/audio drivers; skips (77) when dosbox or a host C
compiler is unavailable.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
GB = os.path.join(ROOT, "examples", "c", "gameboy")

SMOKE_PROGRAMS = [
    ("hello", """
int main(void) {
    volatile unsigned char *o = (volatile unsigned char *)0x4C0;
    o[0] = 'H'; o[1] = 'I'; o[2] = '$'; o[3] = 0;
    return 7;
}
""", "HI"),
    ("wide", """
#include <stdint.h>
uint32_t g = 0x12345678u;
uint64_t seed;
int fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
int main(void) {
    volatile unsigned char *o = (volatile unsigned char *)0x4C0;
    uint64_t x;
    seed = 0xcbf29ce484222325ULL;
    x = seed;
    x ^= 0x42ULL;
    x *= 0x100000001b3ULL;
    if ((uint32_t)x == 0x86022805u &&
        (uint32_t)(x >> 32) == 0xaf63ff4cu &&
        (uint32_t)(x >> 1) == 0x43011402u &&
        (uint32_t)(x >> 33) == 0x57b1ffa6u &&
        g == 0x12345678u && fib(10) == 55) {
        o[0] = 'O'; o[1] = 'K'; o[2] = '$'; o[3] = 0;
    } else {
        o[0] = 'B'; o[1] = 'A'; o[2] = 'D'; o[3] = '$'; o[4] = 0;
    }
    return 0;
}
""", "OK"),
]


def u16(data, off):
    return struct.unpack_from("<H", data, off)[0]


def check_mz(path):
    data = open(path, "rb").read()
    assert data[:2] == b"MZ", "missing MZ magic"
    cblp, cp, crlc, cparhdr = u16(data, 2), u16(data, 4), u16(data, 6), u16(data, 8)
    minalloc, maxalloc = u16(data, 10), u16(data, 12)
    ss, sp, ip, cs, lfarlc = u16(data, 14), u16(data, 16), u16(data, 20), u16(data, 22), u16(data, 24)
    assert cp == (len(data) + 511) // 512, (cp, len(data))
    assert cblp == len(data) % 512, (cblp, len(data))
    assert crlc == 0, "DOS32 stub computes bases at run time; no relocations"
    assert cparhdr == 2, cparhdr
    assert lfarlc >= 28, lfarlc
    assert ip == 0 and cs == 0, (ip, cs)
    module_paras = (len(data) - 32 + 15) // 16
    assert ss >= module_paras and sp in (512, 0x8000), (ss, sp)
    assert minalloc == maxalloc == ss + sp // 16 - module_paras, (minalloc, maxalloc)


def run_dosbox(dosbox, workdir, commands, timeout=150):
    env = dict(os.environ)
    env.setdefault("SDL_VIDEODRIVER", "dummy")
    env.setdefault("SDL_AUDIODRIVER", "dummy")
    cmd = [dosbox, "-c", f"mount c {workdir}", "-c", "c:"]
    for c in commands:
        cmd += ["-c", c]
    cmd += ["-c", "exit", "-exit"]
    return subprocess.run(cmd, env=env, cwd=workdir, stdin=subprocess.DEVNULL,
                          capture_output=True, timeout=timeout)


def read_output(workdir, name):
    p = os.path.join(workdir, name)
    if not os.path.exists(p):
        return None
    return open(p, "rb").read().decode("ascii", "replace")


def fnv1a64(data):
    h = 0xcbf29ce484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h


def mandel_expected(width, height, max_iter):
    """Byte-exact model of examples/mandelbrot_dos32.c (Q8.8, 320-byte row)."""
    cx_tab = [-560 + (x * 760) // width for x in range(width)]
    cy_tab = [-280 + (y * 560) // height for y in range(height)]
    buf = bytearray(320 * 200)
    for y in range(height):
        cy = cy_tab[y]
        for x in range(width):
            cx = cx_tab[x]
            zx = zy = 0
            i = 0
            while i < max_iter:
                if zx > 512 or zx < -512 or zy > 512 or zy < -512:
                    break
                zx2 = (zx * zx) >> 8
                zy2 = (zy * zy) >> 8
                if zx2 + zy2 > 1024:
                    break
                zxy = (zx * zy) >> 8
                zx = zx2 - zy2 + cx
                zy = (zxy << 1) + cy
                i += 1
            color = 0 if i >= max_iter else (1 + (i * 254) // max_iter) & 0xFF
            buf[y * 320 + x] = color
    return bytes(buf)


def native_gb(cc, workdir, rom, frames):
    out = subprocess.run(
        [os.path.join(workdir, "gb_cli"), "--rom", rom, "--frames", str(frames),
         "--shades", os.path.join(workdir, "SH.BIN")],
        check=True, capture_output=True, text=True)
    line = next(l for l in out.stdout.splitlines() if l.startswith("hash=0x"))
    state = line.split()[0][5:]
    fb = fnv1a64(open(os.path.join(workdir, "SH.BIN"), "rb").read())
    return f"hash={state} fb=0x{fb:016x} frames={frames}"


def parse_gb_output(text, want_vga=False):
    assert text is not None, "missing DOSBox output"
    line = text.strip()
    if want_vga:
        assert line.endswith(" vga=ok"), repr(text)
        line = line[:-7]
    assert line.startswith("hash=0x") and " fb=0x" in line and " frames=" in line, repr(text)
    return line


def main():
    dosbox = shutil.which("dosbox") or shutil.which("dosbox-staging")
    if not dosbox:
        print("[SKIP] dosbox not installed")
        return 77
    cc = shutil.which(os.environ.get("CC", "cc")) or shutil.which("cc") or shutil.which("clang")
    if not cc:
        print("[SKIP] no host C compiler for native Game Boy comparison")
        return 77

    td = tempfile.mkdtemp(prefix="cf_dos32_")
    try:
        # 1/2. Small protected-mode programs in one DOSBox session.
        cmds = []
        expected = {}
        for name, src, want in SMOKE_PROGRAMS:
            cpath = os.path.join(td, name + ".c")
            epath = os.path.join(td, name.upper() + ".EXE")
            open(cpath, "w").write(src)
            subprocess.run([CFABRIC, "--target=i386-dos", "-o", epath, cpath], check=True)
            check_mz(epath)
            cmds.append(f"{name.upper()}.EXE > {name.upper()}.TXT")
            expected[name.upper() + ".TXT"] = want
        # A TS entry statement and a conditional call in a typed function
        # share the DOS output buffer. A '$' in the message must survive.
        ts = os.path.join(td, "TS.EXE")
        src = """
            console.log("Hello, DOS!");
            function main(): void {
                if (factorial(5) === 120) console.log("Price:", "$5");
            }
            function factorial(n: number): number {
                if (n <= 1) return 1;
                return n * factorial(n - 1);
            }
        """
        result = subprocess.run([CFABRIC, "--target=i386-dos", "--lang=ts", "-o", ts, "-e", src],
                                capture_output=True, text=True)
        if "was disabled at build time" not in result.stderr:
            assert result.returncode == 0, result.stderr
            check_mz(ts)
            cmds.append("TS.EXE > TS.TXT")
            expected["TS.TXT"] = "Hello, DOS!\r\nPrice: $5\r\n"
        smoke_count = len(cmds)
        # Native VGA mode 13h Mandelbrot: reduced build and full 320x200 build.
        mandel_c = os.path.join(ROOT, "examples", "mandelbrot_dos32.c")
        mandel_full = os.path.join(td, "MANDEL.EXE")
        subprocess.run([CFABRIC, "--target=i386-dos", "-o", mandel_full,
                        mandel_c], check=True)
        check_mz(mandel_full)
        mandel_small = os.path.join(td, "MDEMO.EXE")
        subprocess.run([CFABRIC, "--target=i386-dos", "-DMANDEL_WIDTH=80",
                        "-DMANDEL_HEIGHT=50", "-DMANDEL_MAX_ITER=16",
                        "-o", mandel_small, mandel_c], check=True)
        cmds.append("MANDEL.EXE > MD.TXT")
        cmds.append("MDEMO.EXE > MDS.TXT")
        expected["MD.TXT"] = (
            "fb=0x%016x\r\n" % fnv1a64(mandel_expected(320, 200, 48)))
        expected["MDS.TXT"] = (
            "fb=0x%016x\r\n" % fnv1a64(mandel_expected(80, 50, 16)))

        r = run_dosbox(dosbox, td, cmds)
        assert r.returncode == 0, f"dosbox failed: {r.stderr[-500:]!r}"
        for name, want in expected.items():
            got = read_output(td, name)
            assert got == want, (name, got, want)
        print(f"[PASS] {smoke_count} DOS32 smoke programs + native VGA Mandelbrot full/small")

        # 3/4. Game Boy front end against native gb_cli for Mandelbrot and
        # dmg-acid2 (non-blank framebuffer), plus default GAME.GB handling.
        # --arch=gb pads the ROM only for a lowercase .gb output path; compile
        # to a temporary lowercase name, then expose the 8.3 DOS filename.
        mandel_gen = os.path.join(td, "mandel_gen.gb")
        subprocess.run([CFABRIC, "--arch=gb", "-o", mandel_gen,
                        os.path.join(ROOT, "examples", "mandelbrot_gb.c")], check=True)
        mandel = os.path.join(td, "MANDEL.GB")
        shutil.copy(mandel_gen, mandel)
        acid_src = os.path.join(GB, "roms", "dmg-acid2.gb")
        acid = os.path.join(td, "ACID.GB")
        shutil.copy(acid_src, acid)
        shutil.copy(acid_src, os.path.join(td, "GAME.GB"))
        gbdos = os.path.join(td, "GBDOS.EXE")
        subprocess.run([CFABRIC, "--target=i386-dos", "-DGB_DOS_DEFAULT_FRAMES=2",
                        "-o", gbdos, os.path.join(GB, "gb_dos.c")], check=True)
        check_mz(gbdos)
        # Native reference hashes.
        shutil.copy(os.path.join(ROOT, "examples", "c", "gameboy", "gb_cli.c"),
                    os.path.join(td, "gb_cli.c"))
        subprocess.run([cc, "-O2", "-std=c99",
                        os.path.join(GB, "gb_cli.c"), "-o", os.path.join(td, "gb_cli")],
                       check=True, cwd=ROOT)
        want_mandel = native_gb(cc, td, mandel, 10)
        want_acid = native_gb(cc, td, acid, 10)
        want_default = native_gb(cc, td, acid, 2)

        want_acid2 = native_gb(cc, td, acid, 2)
        cmds = [
            "GBDOS.EXE MANDEL.GB 10 vga > M.TXT",
            "GBDOS.EXE ACID.GB 10 vga > A.TXT",
            "GBDOS.EXE ACID.GB 10 render 3 > R.TXT",
            "GBDOS.EXE ACID.GB 2 fast > F.TXT",
            "GBDOS.EXE > D.TXT",
        ]
        r = run_dosbox(dosbox, td, cmds)
        assert r.returncode == 0, f"dosbox failed: {r.stderr[-500:]!r}"
        got_mandel = parse_gb_output(read_output(td, "M.TXT"), want_vga=True)
        got_acid = parse_gb_output(read_output(td, "A.TXT"), want_vga=True)
        got_render = parse_gb_output(read_output(td, "R.TXT"))
        got_fast = parse_gb_output(read_output(td, "F.TXT"))
        got_default = parse_gb_output(read_output(td, "D.TXT"))
        assert got_mandel == want_mandel, ("mandel", got_mandel, want_mandel)
        assert got_acid == want_acid, ("acid", got_acid, want_acid)
        assert got_render == want_acid, ("render", got_render, want_acid)
        assert got_fast == want_acid2, ("fast", got_fast, want_acid2)
        assert got_default == want_acid2, ("default", got_default, want_acid2)
        zero_fb = fnv1a64(bytes(160 * 144))
        assert f"fb=0x{zero_fb:016x}" not in got_acid, "dmg-acid2 framebuffer was blank"
        print("[PASS] DOSBox Game Boy Mode X/Mandelbrot/dmg-acid2 parity + vga/fast/render")
        return 0
    finally:
        shutil.rmtree(td, ignore_errors=True)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.TimeoutExpired as e:
        print(f"[FAIL] timeout: {e}")
        sys.exit(1)
