#!/usr/bin/env python3
"""Run the long double corpus program as an IA-32 multiboot image."""
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
SOURCE = ROOT / "tests/programs/45_long_double.c"

# This program uses only %d conversions. Send each full 32-bit argument
# through the debug port so the host can compare against its native printf.
START = """
.section .text.start,"ax"
.long 0x1badb002,0, -0x1badb002
.globl _start
_start:
 mov $0x800000,%esp
 fninit
 call main
 out %al,$0xf4
 hlt
.globl printf
printf:
 mov 4(%esp),%edx
 lea 8(%esp),%ecx
1:
 mov (%edx),%al
 inc %edx
 test %al,%al
 jz 2f
 cmp $37,%al
 jne 1b
 mov (%ecx),%eax
 add $4,%ecx
 out %al,$0xe9
 shr $8,%eax
 out %al,$0xe9
 shr $8,%eax
 out %al,$0xe9
 shr $8,%eax
 out %al,$0xe9
 jmp 1b
2:
 xor %eax,%eax
 ret
"""
LINK = """
ENTRY(_start)
SECTIONS { . = 0x100000; .text : { *(.text.start) *(.text*) } .rodata : { *(.rodata*) } .data : { *(.data*) } .bss : { *(.bss*) } }
"""


def main():
    linker = ["ld.lld"] if shutil.which("ld.lld") else ["zig", "ld.lld"]
    for tool in ("clang", "qemu-system-i386", linker[0]):
        if not shutil.which(tool):
            print(f"SKIP missing {tool}")
            return
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        (work / "start.S").write_text(START)
        (work / "script.ld").write_text(LINK)
        subprocess.run(["clang", SOURCE, "-o", "host"], cwd=work, check=True)
        expected = [int(x) for x in subprocess.check_output([work / "host"]).split()]
        subprocess.run(["clang", "-target", "i386-linux", "-c", "start.S"], cwd=work, check=True)
        for opt in ("-O0", "-O2"):
            subprocess.run([ROOT / "cfabric", "--target=i386-linux", opt, "-c",
                            SOURCE, "-o", "main.o"], cwd=work, check=True)
            subprocess.run([*linker, "-m", "elf_i386", "-T", "script.ld", "start.o",
                            "main.o", "-o", "test.elf"], cwd=work, check=True)
            run = subprocess.run(["qemu-system-i386", "-display", "none", "-no-reboot",
                                  "-kernel", "test.elf", "-debugcon", "file:out", "-device",
                                  "isa-debug-exit,iobase=0xf4,iosize=0x04"], cwd=work, timeout=10)
            # isa-debug-exit returns (guest_status << 1) | 1.
            assert run.returncode == 1, run.returncode
            actual = [x for x, in struct.iter_unpack("<i", (work / "out").read_bytes())]
            assert actual == expected, (opt, actual, expected)
            print(f"PASS i386 {opt} long double ({len(actual)} results)")


if __name__ == "__main__":
    main()
