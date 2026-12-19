#!/usr/bin/env python3
"""Exercise the static linker with s390x ELF64 objects."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from test_s390x_enc import find_mc
from test_s390x_object import CFABRIC, Elf64

SIM = Path(__file__).with_name("s390x_sim.py")


def run(*args, **kwargs):
    r = subprocess.run(args, capture_output=True, **kwargs)
    assert r.returncode == 0, (args, r.stderr)
    return r.stdout


def check_llvm_objects(td):
    mc = find_mc()
    if not mc:
        print("SKIP: llvm-mc unavailable for independent s390x relocation checks")
        return
    start, helper, image = td / "entry.o", td / "helper.o", td / "asm.elf"
    # The call is backwards. Both the four-byte LARL field and the final
    # one-byte relocation end exactly at their section boundary.
    run(mc, "-triple=s390x-linux-gnu", "-filetype=obj", "-o", start, input=b"""
        .text
        .globl _start
    _start:
        brasl %r14, helper@PLT
        lghi %r1,248
        svc 0
        larl %r3,mydata
        .data
        .globl fields
    fields:
        .quad mydata + 3
        .long mydata
        .long helper - .
        .short small
        .byte small
    """)
    run(mc, "-triple=s390x-linux-gnu", "-filetype=obj", "-o", helper, input=b"""
        .globl helper
    helper:
        lghi %r2,42
        br %r14
        .data
        .globl mydata
    mydata:
        .quad 10
    """)
    run(CFABRIC, "--linker=cfabric", "--defsym=small=123", "-o", image, helper, start)
    elf = Elf64(image.read_bytes())
    syms = {s["name"]: s["value"] for s in elf.symbols()}
    assert syms["helper"] == 0x1000000
    assert struct.unpack_from(">Q", elf.data, 24)[0] == syms["_start"]
    assert struct.unpack_from(">QIiHB", elf.section_data(".data"), 8) == (
        syms["mydata"] + 3, syms["mydata"], syms["helper"] - syms["fields"] - 12, 123, 123)
    disp, = struct.unpack_from(">i", elf.section_data(".text"), syms["_start"] - syms["helper"] + 14)
    assert syms["_start"] + 12 + disp * 2 == syms["mydata"]
    r = subprocess.run([sys.executable, SIM, image], input=b"", capture_output=True)
    assert r.returncode == 42 and not r.stderr, r
    print("ok: LLVM s390x relocations and explicit _start")


def main():
    with tempfile.TemporaryDirectory() as d:
        td = Path(d)
        check_llvm_objects(td)


if __name__ == "__main__":
    main()
