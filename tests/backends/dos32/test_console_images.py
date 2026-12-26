#!/usr/bin/env python3
"""Check complete load modules and measure instructions separately from data."""
import os
from pathlib import Path
import shutil
import sys
import subprocess
import tempfile

from test_dos32_dosbox import CFABRIC, ROOT, SMOKE_PROGRAMS, check_mz, fnv1a64, mandel_expected

sys.path.insert(0, str(Path(ROOT) / "tests/backends/8086"))
from test_8086_dosbox import check_mz as check_mz16

# One entry per instruction. Match the entire image so padding, stray
# wrappers or a second copy of the message all fail the size check.
COM = ["ba 0c 01", "b4 09", "cd 21", "b8 00 4c", "cd 21"]
MZ = ["0e", "1f", "ba 0e 00", *COM[1:]]
CPM = ["11 0c 01", "0e 09", "cd 05 00", "21 00 00", "c9"]
TARGETS = [
    ("i386-dos", "exe", MZ),
    ("8086", "exe", MZ),
    ("8086", "com", COM),
    ("z80", "com", CPM),
]
TEXT = b"Hello, world!\r\n$"
HELLO = 'int puts(const char *s); int main(void) { puts("Hello, world!"); return 0; }'
DYNAMIC = '''
int puts(const char *s);
int putchar(int c);
int main(void) {
    int i = 0;
    while (i < 2) { puts("hi $"); i++; }
    putchar(33);
    return 8;
}
'''


def compile_image(td, arch, ext, src, flags=()):
    path = td / f"test.{ext}"
    source = td / "test.c"
    source.write_text(src)
    args = [CFABRIC, f"--arch={arch}", *flags, str(source), "-o", str(path)]
    subprocess.run(args, check=True, cwd=td)
    if ext == "exe":
        assert path.stat().st_size % 512 == 0
        (check_mz16 if arch == "8086" else check_mz)(path)
    return path.read_bytes()


def emulators(td):
    qemu = shutil.which("qemu-system-i386")
    nasm = shutil.which("nasm")
    backend = Path(ROOT) / "tests/backends"
    if qemu and nasm:
        subprocess.run([nasm, "-f", "bin", backend / "8086/i8086_dos_boot.asm",
                        "-o", td / "boot.bin"], check=True)
    else:
        print("[SKIP] DOS execution requires qemu-system-i386 and nasm")
    runner = td / "z80"
    subprocess.run([os.environ.get("CC", "cc"), "-O2", backend / "z80/z80_bdos_run.c",
                    "-o", runner], check=True)

    def verify(arch, image, out, status):
        if arch == "z80":
            (td / "cpm.com").write_bytes(image)
            result = subprocess.check_output([runner, td / "cpm.com"], timeout=10)
            assert result == out + f"HL={status}\n".encode(), result
        elif qemu and nasm:
            assert len(image) <= 32 * 512
            # Deliberately dirty the uninitialized tail of the load area.
            payload = image.ljust(32 * 512, b"\xa5")
            disk = td / "disk.img"
            disk.write_bytes(((td / "boot.bin").read_bytes() + payload).ljust(1474560, b"\0"))
            run = subprocess.run([qemu, "-machine", "pc", "-boot", "a", "-nic", "none",
                                  "-drive", f"if=floppy,format=raw,file={disk}",
                                  "-display", "none", "-serial", "stdio", "-no-reboot",
                                  "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"],
                                 input=b"", capture_output=True, timeout=30)
            assert (run.returncode, run.stdout) == (2 * status + 1, out), run
    return verify


def main():
    with tempfile.TemporaryDirectory() as work:
        td = Path(work)
        verify = emulators(td)
        for arch, ext, instructions in TARGETS:
            flags = ["--cpu=8086"] if arch == "8086" else []
            image = compile_image(td, arch, ext, HELLO, flags=flags)
            piped = td / f"pipe.{ext}"
            subprocess.run([CFABRIC, f"--arch={arch}", *flags, "-o", piped, "-"],
                           input=HELLO, text=True, cwd=td, check=True)
            assert piped.read_bytes() == image
            header = 32 if ext == "exe" else 0
            code = bytes.fromhex(" ".join(instructions))
            payload = code + TEXT
            if header:
                assert len(image) == 512
                payload = payload.ljust(480, b"\0")
            assert image[header:] == payload, image.hex()
            print(f"{arch:9} .{ext}  {len(instructions)} instructions  "
                  f"{len(code)} code + {len(TEXT)} text + {header} header + {len(payload) - len(code) - len(TEXT)} padding = {len(image)} bytes")
            verify(arch, image, TEXT[:-1], 0)
            end = compile_image(td, arch, ext, "int main(void) {return 7;}", flags=flags)
            expected = bytes.fromhex("210700c9" if arch == "z80" else "b8074ccd21")
            assert end[header:] == (expected.ljust(480, b"\0") if header else expected)
            dynamic = compile_image(td, arch, ext, DYNAMIC, flags=flags)
            verify(arch, dynamic, b"hi $\r\nhi $\r\n!", 8)
            dollar = compile_image(td, arch, ext, HELLO.replace("Hello, world!", "$5"), flags=flags)
            verify(arch, dollar, b"$5\r\n", 0)

        args = 'int main(int argc, char **argv) {return argc == 3 && argv[2][0] == 98 ? 42 : 1;}'
        verify("8086", compile_image(td, "8086", "exe", args), b"", 42)
        for name, src, want in SMOKE_PROGRAMS:
            image = compile_image(td, "i386-dos", "exe", src)
            assert b"GAME.GB" not in image and b"\xb8\x00\x3d\xcd\x21" not in image
            assert b"\xb8\x13\x00\xcd\x10" not in image
            verify("i386-dos", image, want.encode(), 7 if name == "hello" else 0)

        bss = 'volatile int x[2048]; int main(void) {return x[2047] == 0 ? 42 : 1;}'
        for arch, ext in [("i386-dos", "exe"), ("8086", "com"), ("8086", "exe")]:
            image = compile_image(td, arch, ext, bss)
            assert len(image) <= 1024
            verify(arch, image, b"", 42)
        frame = """volatile char global[40000];
int main(void) {
    volatile char local[30000];
    global[39999] = 42;
    for (int i = 0; i < 30000; ++i) local[i] = 1;
    return global[39999];
}"""
        verify("i386-dos", compile_image(td, "i386-dos", "exe", frame), b"", 42)
        for ext in ("com", "exe"):
            r = subprocess.run([CFABRIC, "--arch=8086", "-o", td / ("frame." + ext), "-"],
                               input=frame, text=True, capture_output=True)
            assert r.returncode == 1 and "stack" in r.stderr, r.stderr
        preload = '#pragma cf dos preload "DATA.BIN"\nint main(void){return *(volatile char *)0x4a0;}'
        image = compile_image(td, "i386-dos", "exe", preload)
        assert b"DATA.BIN" in image and b"\xcd\x10" not in image
        verify("i386-dos", image, b"", 1)
        demo = (Path(ROOT) / "examples/mandelbrot_dos32.c").read_text()
        image = compile_image(td, "i386-dos", "exe", demo)
        assert b"\xb8\x13\x00\xcd\x10" in image and b"\xb8\x00\x3d\xcd\x21" not in image
        expected = fnv1a64(mandel_expected(320, 200, 48))
        verify("i386-dos", image, f"fb=0x{expected:016x}\r\n".encode(), 0)


if __name__ == "__main__":
    main()
