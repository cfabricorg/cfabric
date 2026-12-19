#!/usr/bin/env python3
"""Structural checks for CFabric's s390x ELF64 object writer.

No s390x linker is needed: the test parses the emitted ET_REL file directly
and checks the machine, sections, symbols and relocation types it expects for
a program that calls an external function and uses a string literal.  A
second build targets z/OS and checks the EBCDIC string conversion.

    python3 tests/test_s390x_object.py
"""
import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CFABRIC = os.path.join(ROOT, "cfabric")

R_390_64 = 22
R_390_PLT32DBL = 20


class Elf64:
    def __init__(self, data):
        self.data = data
        assert data[:4] == b"\x7fELF", "not an ELF file"
        assert data[4] == 2 and data[5] == 2, "not big-endian ELF64"
        self.type, self.machine = struct.unpack_from(">HH", data, 16)
        self.shoff, = struct.unpack_from(">Q", data, 40)
        self.shentsize, self.shnum, self.shstrndx = struct.unpack_from(">HHH", data, 58)
        self.sections = []
        for i in range(self.shnum):
            base = self.shoff + i * self.shentsize
            name, stype = struct.unpack_from(">II", data, base)
            flags, addr, off, size = struct.unpack_from(">QQQQ", data, base + 8)
            link, info = struct.unpack_from(">II", data, base + 40)
            entsize, = struct.unpack_from(">Q", data, base + 56)
            self.sections.append(dict(name=name, type=stype, off=off, size=size,
                                      link=link, info=info, entsize=entsize))
        strtab = self.sections[self.shstrndx]
        self.shstr = data[strtab["off"]:strtab["off"] + strtab["size"]]
        for s in self.sections:
            s["name"] = self._str(self.shstr, s["name"])

    @staticmethod
    def _str(tab, off):
        end = tab.index(b"\0", off)
        return tab[off:end].decode()

    def by_name(self, name):
        for s in self.sections:
            if s["name"] == name:
                return s
        return None

    def section_data(self, name):
        s = self.by_name(name)
        return self.data[s["off"]:s["off"] + s["size"]] if s else b""

    def symbols(self):
        symtab = self.by_name(".symtab")
        strtab = self.sections[symtab["link"]]
        names = self.data[strtab["off"]:strtab["off"] + strtab["size"]]
        out = []
        for off in range(symtab["off"], symtab["off"] + symtab["size"], 24):
            name, info, other, shndx = struct.unpack_from(">IBBH", self.data, off)
            value, size = struct.unpack_from(">QQ", self.data, off + 8)
            out.append(dict(name=self._str(names, name) if name else "",
                            info=info, shndx=shndx, value=value, size=size))
        return out

    def relocations(self, section=".rela.text"):
        rela = self.by_name(section)
        if not rela:
            return []
        syms = self.symbols()
        out = []
        for off in range(rela["off"], rela["off"] + rela["size"], 24):
            r_off, r_info, r_add = struct.unpack_from(">QQq", self.data, off)
            out.append(dict(off=r_off, sym=syms[r_info >> 32], type=r_info & 0xFFFFFFFF,
                            addend=r_add))
        return out


SRC = r"""
extern int putchar(int);
const char *msg = "hello";
char ch = 'A';
int main(void) { putchar(msg[0]); return ch; }
"""


def build(td, extra):
    src = os.path.join(td, "p.c")
    obj = os.path.join(td, "p.o")
    with open(src, "w") as f:
        f.write(SRC)
    r = subprocess.run([CFABRIC, "--arch=s390x"] + extra + ["-c", src, "-o", obj],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr, file=sys.stderr)
        raise SystemExit("cfabric failed")
    with open(obj, "rb") as f:
        return Elf64(f.read())


def main():
    with tempfile.TemporaryDirectory() as td:
        elf = build(td, [])
        assert elf.type == 1 and elf.machine == 22, "expected ET_REL/EM_S390"
        for sec in (".text", ".rodata", ".data", ".rela.text", ".symtab", ".strtab"):
            assert elf.by_name(sec), f"missing section {sec}"
        syms = elf.symbols()
        names = {s["name"] for s in syms}
        assert "main" in names and "putchar" in names, names
        relocs = elf.relocations()
        assert any(r["type"] == R_390_PLT32DBL and r["sym"]["name"] == "putchar"
                   and r["addend"] == 2 for r in relocs), relocs
        rodata_idx = elf.sections.index(elf.by_name(".rodata"))
        drels = elf.relocations(".rela.data")
        assert any(r["type"] == R_390_64 and r["sym"]["shndx"] == rodata_idx
                   for r in drels), drels
        assert elf.section_data(".rodata").startswith(b"hello\0"), "string pool missing"
        print(f"ok: linux object ({len(relocs)} text + {len(drels)} data relocations, "
              f"{len(syms)} symbols)")

        elf = build(td, ["--target=s390x-zos"])
        assert elf.type == 1 and elf.machine == 22
        assert elf.section_data(".rodata").startswith(b"\x88\x85\x93\x93\x96"), \
            elf.section_data(".rodata")
        assert b"\xc1" in elf.section_data(".data"), "char initializer is not EBCDIC"
        main_sym = next(s for s in elf.symbols() if s["name"] == "main")
        assert main_sym["value"] != 0 and main_sym["size"] > 0, \
            "z/OS main has no OS-linkage wrapper"
        print("ok: z/OS object (EBCDIC literals, char initializer, OS-linkage main)")

        # The canonical z/OS hello world: the format string must be EBCDIC and
        # puts must be a PLT relocation for the z/OS linker.
        hello = os.path.join(td, "hello.c")
        with open(hello, "w") as f:
            f.write('extern int puts(const char *);\n'
                    'int main(void) { puts("Hello, world!"); return 0; }\n')
        obj = os.path.join(td, "hello.o")
        r = subprocess.run([CFABRIC, "--target=s390x-zos", "-c", hello, "-o", obj],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        with open(obj, "rb") as f:
            hello_elf = Elf64(f.read())
        assert hello_elf.section_data(".rodata") == \
            b"\xc8\x85\x93\x93\x96\x6b\x40\xa6\x96\x99\x93\x84\x5a\x00", \
            hello_elf.section_data(".rodata")
        hrels = hello_elf.relocations()
        assert any(x["type"] == R_390_PLT32DBL and x["sym"]["name"] == "puts"
                   for x in hrels), hrels
        print("ok: z/OS hello world (EBCDIC 'Hello, world!' + puts PLT)")


if __name__ == "__main__":
    main()
