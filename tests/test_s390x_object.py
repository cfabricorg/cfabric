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
                            info=info, visibility=other & 3, shndx=shndx, value=value, size=size))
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


def build(td, extra, source=SRC):
    src = os.path.join(td, "p.c")
    obj = os.path.join(td, "p.o")
    with open(src, "w") as f:
        f.write(source)
    r = subprocess.run([CFABRIC, "--arch=s390x"] + extra + ["-c", src, "-o", obj],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr, file=sys.stderr)
        raise SystemExit("cfabric failed")
    with open(obj, "rb") as f:
        return Elf64(f.read())


def check_image(td):
    src = os.path.join(td, "image.c")
    exe = os.path.join(td, "image")
    with open(src, "w") as f:
        f.write(SRC)
    subprocess.run([CFABRIC, "--arch=s390x", src, "-o", exe], check=True)
    assert os.access(exe, os.X_OK), "Linux image is not executable"
    with open(exe, "rb") as f:
        data = f.read()
    phoff, = struct.unpack_from(">Q", data, 32)
    entsize, count = struct.unpack_from(">HH", data, 54)
    loads = []
    for i in range(count):
        kind, flags, off, va, _, size, _, align = struct.unpack_from(
            ">IIQQQQQQ", data, phoff + entsize * i)
        if kind == 1:  # Linux maps PT_LOAD segments at page granularity.
            assert align == 4096 and off % align == va % align, (off, va, align)
            assert off + size <= len(data)
            loads.append(flags)
    assert loads == [5, 6], loads
    print("ok: executable image with aligned PT_LOAD segments")


def check_references(td):
    elf = build(td, [], """
        extern int outside;
        int x;
        int *p = &x;
        int x __attribute__((weak)) = 4;
        static int y = 7;
        int main(void) {
            static void *dest[] = {&&there};
            if (outside) goto *dest[0];
            goto *&&there;
        there: return outside + y + x;
        }
    """)
    syms = elf.symbols()
    first_global = elf.by_name(".symtab")["info"]
    assert all((s["info"] >> 4 == 0) == (i < first_global) for i, s in enumerate(syms))
    assert any(s["name"] == "y" for s in syms[:first_global])
    text = elf.relocations()
    data = elf.relocations(".rela.data")
    assert any(r["type"] == R_390_64 and r["sym"]["name"] == "outside"
               and r["sym"]["shndx"] == 0 for r in text), text
    x = next(s for s in syms if s["name"] == "x")
    assert x["info"] >> 4 == 2, "lost weak binding"
    assert any(r["sym"] == x and r["addend"] == 0 for r in text), text
    assert elf.section_data(".data")[x["value"]:x["value"] + 4] == b"\0\0\0\x04"
    assert any(r["sym"] == x and r["addend"] == 0 for r in data), data
    # Both &&there expressions must refer to the same instruction.
    text_idx = elf.sections.index(elf.by_name(".text"))
    label, = (r["addend"] for r in data if r["sym"]["shndx"] == text_idx)
    assert 0 < label < elf.by_name(".text")["size"]
    assert any(r["sym"]["shndx"] == text_idx and r["addend"] == label for r in text), text
    print("ok: static data, tentative definitions, external and label references")

    # This static function has no callers, but its label addresses are
    # still referenced by the jump table in .data.
    for flags in ([], ["--gc-functions"]):
        elf = build(td, flags, """
            static int f(int n) {
                static void *dest[] = {&&a, &&b};
                goto *dest[n];
            a: return 34;
            b: return 99;
            }
            int main(void) { return 42; }
        """)
        syms = {s["name"]: s for s in elf.symbols()}
        labels = elf.relocations(".rela.data")
        assert len({r["addend"] for r in labels}) == 2, labels
        assert all(r["type"] == R_390_64 and r["sym"]["shndx"] == syms["f"]["shndx"]
                   and syms["f"]["value"] <= r["addend"] < syms["main"]["value"]
                   for r in labels), labels
    print("ok: jump table in an uncalled static function")

    # One more pointer than the former fixed-size relocation table.
    elf = build(td, [], "int x; int *a[] = {" + "&x," * 4097 + "};")
    assert len(elf.relocations(".rela.data")) == 4097
    print("ok: large pointer initializer table")


def main():
    with tempfile.TemporaryDirectory() as td:
        check_image(td)
        check_references(td)
        elf = build(td, [])
        assert elf.type == 1 and elf.machine == 22, "expected ET_REL/EM_S390"
        assert elf.data[7] == 0, "unexpected Linux OSABI"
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
        assert elf.data[7] == 255, "missing experimental z/OS ABI marker"
        assert elf.section_data(".rodata").startswith(b"\x88\x85\x93\x93\x96"), \
            elf.section_data(".rodata")
        assert b"\xc1" in elf.section_data(".data"), "char initializer is not EBCDIC"
        main_sym = next(s for s in elf.symbols() if s["name"] == "main")
        assert main_sym["value"] != 0 and main_sym["size"] > 0, \
            "z/OS main has no OS-linkage wrapper"
        start = main_sym["value"]
        wrapper = elf.section_data(".text")[start:start + main_sym["size"]]
        assert wrapper[:2] == b"\xc0\xf0", "expected LARL r15"
        assert b"\xe3\x20\x10\x00\x00\x04" not in wrapper, "main(void) reads argc"
        pool = start + 2 * struct.unpack_from(">i", wrapper, 2)[0]
        assert pool % 8 == 0 and pool + 8 <= elf.by_name(".text")["size"]
        stack, = (r for r in elf.relocations() if r["off"] == pool)
        assert stack["type"] == R_390_64
        assert elf.sections[stack["sym"]["shndx"]]["name"] == ".bss"
        assert 0 < stack["addend"] <= elf.by_name(".bss")["size"] - 160
        print("ok: z/OS object (EBCDIC literals, char initializer, OS-linkage main)")

        weak = build(td, ["--target=s390x-zos"], """
            extern int alias(const char *) __asm__("real_name");
            __attribute__((weak, visibility("hidden"))) int main(void) {
                return alias("hidden");
            }
        """)
        entry = next(s for s in weak.symbols() if s["name"] == "main")
        assert entry["info"] >> 4 == 2 and entry["visibility"] == 2, entry
        assert any(r["sym"]["name"] == "real_name" and r["type"] == R_390_PLT32DBL
                   for r in weak.relocations())
        # The runtime argument shares its spelling with the attribute.
        rodata_idx = weak.sections.index(weak.by_name(".rodata"))
        arg, = (r["addend"] for r in weak.relocations() if r["sym"]["shndx"] == rodata_idx)
        assert weak.section_data(".rodata")[arg:arg+7] == b"\x88\x89\x84\x84\x85\x95\0"
        print("ok: z/OS weak main, hidden visibility and assembler labels")

        # The canonical z/OS hello world: the format string must be EBCDIC and
        # puts must have a PLT relocation.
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
