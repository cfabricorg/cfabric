#!/usr/bin/env python3
"""OpenRISC ELF32 object output test (structural).

tests/or1k/object_main.c is compiled with `cfabric --arch=or1k -c` into a
big-endian ELF32 EM_OPENRISC relocatable object.  There is no OpenRISC
assembler or linker on the test machine (LLVM has no or1k backend), so the
object is verified structurally instead of being linked and executed: the
ELF container, section layout, symbol table and relocation records (HI16/LO16
address pairs, REL26 calls, 32-bit data) are parsed and checked here.

The same object can be linked on a machine with an OpenRISC binutils
toolchain (or1k-linux-gnu-ld).
"""
import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
SRC = os.path.join(ROOT, "tests", "or1k", "object_main.c")

EM_OPENRISC = 92
R_OR1K_32 = 1
R_OR1K_LO16 = 4
R_OR1K_HI16 = 5
R_OR1K_REL26 = 6


def run(cmd, timeout=60):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def parse_elf(data):
    assert data[0:4] == b"\x7fELF", "missing ELF header"
    assert data[4] == 1, "not ELFCLASS32"
    assert data[5] == 2, "not big-endian"
    e_type, e_machine = struct.unpack(">HH", data[0x10:0x14])
    e_flags, = struct.unpack(">I", data[0x24:0x28])
    e_shoff, = struct.unpack(">I", data[0x20:0x24])
    e_shentsize, e_shnum, e_shstrndx = struct.unpack(">HHH", data[0x2E:0x34])

    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        name, stype, flags, addr, soff, size, link, info, align, entsize = \
            struct.unpack(">10I", data[off:off + 40])
        sections.append(dict(name=name, type=stype, offset=soff, size=size,
                             link=link, info=info, entsize=entsize, data=b""))
    shstr = sections[e_shstrndx]
    names = data[shstr["offset"]:shstr["offset"] + shstr["size"]]
    for sec in sections:
        start = sec["name"]
        end = names.find(b"\0", start)
        sec["sname"] = names[start:end].decode()
        sec["data"] = data[sec["offset"]:sec["offset"] + sec["size"]]
    return dict(e_type=e_type, e_machine=e_machine, e_flags=e_flags, sections=sections)


def symbols(elf):
    symtab = next(s for s in elf["sections"] if s["sname"] == ".symtab")
    strtab = next(s for s in elf["sections"] if s["sname"] == ".strtab")["data"]
    out = []
    for i in range(0, symtab["size"], 16):
        name, value, size, info, other, shndx = struct.unpack(
            ">IIIBBH", symtab["data"][i:i + 16])
        end = strtab.find(b"\0", name)
        out.append(dict(name=strtab[name:end].decode(), value=value, size=size,
                        bind=info >> 4, type=info & 0xF, shndx=shndx))
    return out


def relocations(elf):
    out = []
    for sec in elf["sections"]:
        if sec["type"] != 9:  # SHT_REL
            continue
        for i in range(0, sec["size"], 8):
            r_offset, r_info = struct.unpack(">II", sec["data"][i:i + 8])
            out.append(dict(section=sec["sname"], offset=r_offset,
                            sym=r_info >> 8, type=r_info & 0xFF))
    return out


def main():
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        sys.exit(1)

    print("\n=== OpenRISC ELF32 Object Output (structural) ===")
    with tempfile.TemporaryDirectory() as td:
        obj = os.path.join(td, "object_main.o")
        r = run([CF, "--arch=or1k", "-c", "-o", obj, SRC])
        assert r.returncode == 0, f"OpenRISC object build failed: {r.stderr}"

        data = open(obj, "rb").read()
        elf = parse_elf(data)
        assert elf["e_type"] == 1, "not ET_REL"
        assert elf["e_machine"] == EM_OPENRISC, f"not EM_OPENRISC (got {elf['e_machine']})"
        assert elf["e_flags"] == 0, f"unexpected e_flags {elf['e_flags']:#x}"
        print(f"  [PASS] emitted big-endian ELF32 EM_OPENRISC relocatable object ({len(data)} bytes)")

        names = {s["sname"] for s in elf["sections"]}
        for want in (".text.kmain", ".rodata", ".data", ".bss", ".symtab",
                     ".strtab", ".shstrtab", ".rel.text.kmain"):
            assert want in names, f"missing section {want}"
        print(f"  [PASS] section layout ({len(names)} sections)")

        syms = {s["name"]: s for s in symbols(elf)}
        for want in ("kmain", "g_count", "g_arr", "putchar"):
            assert want in syms, f"missing symbol {want}"
        assert syms["kmain"]["bind"] == 1 and syms["kmain"]["type"] == 2, "kmain is not a global FUNC"
        assert syms["g_count"]["type"] == 1 and syms["g_arr"]["type"] == 1, "globals are not OBJECTs"
        assert syms["putchar"]["shndx"] == 0, "putchar is not undefined"
        print("  [PASS] symbols: kmain (FUNC), g_count/g_arr (OBJECT), putchar (UND)")

        rels = relocations(elf)
        types = {r["type"] for r in rels}
        assert types <= {R_OR1K_32, R_OR1K_HI16, R_OR1K_LO16, R_OR1K_REL26}, \
            f"unexpected relocation types {types}"
        assert R_OR1K_HI16 in types and R_OR1K_LO16 in types, "no HI16/LO16 address pairs"
        assert R_OR1K_REL26 in types, "no REL26 call relocations"
        # Every HI16 must be followed by its LO16 at +4 against the same symbol.
        for i, r in enumerate(rels):
            if r["type"] != R_OR1K_HI16:
                continue
            lo = rels[i + 1] if i + 1 < len(rels) else None
            assert lo and lo["type"] == R_OR1K_LO16 and lo["offset"] == r["offset"] + 4 \
                   and lo["sym"] == r["sym"], "HI16 without the matching LO16"
        print(f"  [PASS] relocations: {len(rels)} records (HI16/LO16 pairs, REL26 calls)")

        rodata = next(s for s in elf["sections"] if s["sname"] == ".rodata")["data"]
        assert b"or1k object link ok" in rodata, "string literal missing from .rodata"
        print("  [PASS] string literal present in .rodata")

    print("\n[OpenRISC object] all checks passed.")


if __name__ == "__main__":
    main()
