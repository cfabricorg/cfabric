#!/usr/bin/env python3
"""Exercise the static linker with s390x ELF64 objects."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

from s390x_sim import CPU, ZOS_TEXT
from test_s390x_enc import find_mc
from test_s390x_object import CFABRIC, Elf64

SIM = Path(__file__).with_name("s390x_sim.py")


def run(*args, **kwargs):
    r = subprocess.run(args, capture_output=True, **kwargs)
    assert r.returncode == 0, (args, r.stderr)
    return r.stdout


def fails(message, *args):
    r = subprocess.run([CFABRIC, *args], capture_output=True)
    assert r.returncode != 0 and message in r.stderr.decode(), r


MAIN = r"""
    extern int total;
    extern int sum(int, int, int, int, int, int, int);
    static int local = 1;
    int *p = &total;
    const char *msg = "AB";
    int main(int argc, char **argv) {
        if (argc != 2 || !argv[1] || argv[2]) return 99;
#ifndef __MVS__
        extern int putchar(int);
        putchar(msg[0]);
#endif
        return sum(argc, 2, 3, 4, 5, 6, 7) + *p + local + msg[1] - 'B';
    }
"""
LIB = r"""
    static int local = 2;
    int total = 10;
    int sum(int a,int b,int c,int d,int e,int f,int g) {
        return a+b+c+d+e+f+g+local;
    }
"""


def check_elf(image, zos):
    elf = Elf64(image.read_bytes())
    assert (elf.type, elf.machine, elf.data[7]) == (2, 22, 255 if zos else 0)
    assert os.access(image, os.X_OK)
    entry, phoff = struct.unpack_from(">QQ", elf.data, 24)
    syms = {s["name"]: s for s in elf.symbols()}
    assert entry == syms["main" if zos else "_start"]["value"]
    assert syms["total"]["size"] == 4 and syms["total"]["shndx"] == 2
    assert syms["sum"]["shndx"] == 1
    for i, flags in enumerate((5, 6)):
        typ, prot, off, addr, _, filesz, memsz, align = struct.unpack_from(
            ">IIQQQQQQ", elf.data, phoff + 56 * i)
        assert typ == 1 and prot == flags and off % align == addr % align
        if not i:
            assert addr == 0x1000000 and addr <= entry < addr + filesz
        elif zos:
            assert filesz % 16 == 0 and memsz - filesz == 1 << 20
    return elf


def check_linux(td, sources, objects):
    native = td / "native"
    run(os.environ.get("CC", "cc"), *sources, "-o", native)
    want = subprocess.run([native, "arg"], capture_output=True)
    assert (want.returncode, want.stdout) == (42, b"A")
    cases = [("--link", *objects), ("--linker=cfabric", *reversed(objects)),
             ("--linker=cfabric", *sources), ("--entry=_start", "--link", *objects),
             ("--link", "--gc-sections", *sources)]
    if shutil.which("ar"):
        lib = td / "libsum.a"
        # Darwin ranlib discards non-Mach-O members. The linker scans
        # members itself and does not require the archive symbol index.
        run("ar", "rcS", lib, objects[1])
        cases.append(("--link", objects[0], lib))
        archive = td / "program.a"
        run("ar", "rcS", archive, *reversed(objects))
        cases.append(("--link", archive))
    image = td / "prog"
    for args in cases:
        run(CFABRIC, "--arch=s390x", *args, "-o", image)
        check_elf(image, False)
        got = subprocess.run([sys.executable, SIM, image, "arg"], capture_output=True, input=b"")
        assert not got.stderr and (got.returncode, got.stdout) == (want.returncode, want.stdout), got
    print("ok: Linux source, object and static library links match the host")


def check_zos(td, objects):
    image = td / "zos"
    run(CFABRIC, "--target=s390x-zos", "--link", "--gc-sections", *objects, "-o", image)
    elf = check_elf(image, True)
    assert b"\xc1\xc2\x00" in elf.section_data(".text")
    assert "_start" not in {s["name"] for s in elf.symbols()}
    run_zos(elf)
    sample = td / "argv.c"
    sample.write_text("""int main(int argc, char **argv, char **envp) {
        return argc == 2 && argv[1][0] == '[' && argv[1][1] == 'A' &&
               argv[1][2] == '^' && argv[1][3] == ']' && envp && !envp[0] ? 42 : 99;
    }""")
    run(CFABRIC, "--zos", "--link", sample, "-o", image)
    got = subprocess.run([sys.executable, SIM, image, "[A^]"], capture_output=True)
    assert got.returncode == 42 and not got.stderr, got
    print("ok: z/OS parameter list, static stack, cross-object call and return in r15")


def run_zos(elf, libraries=None):
    # Model the OS caller. No initial stack pointer or Linux syscalls.
    cpu = CPU(elf.data, ["program", "arg"])
    if libraries is not None:
        cpu.bind_imports(libraries)
    else:
        assert cpu.dynamic is None
    argv = cpu.r[15] + 8
    cpu.r[15] = 0
    cpu.r[1] = 0x1000
    cpu.store64(0x1000, 0x1100)
    cpu.store64(0x1008, (1 << 63) | 0x1108)
    cpu.store32(0x1100, 2)
    cpu.store64(0x1108, argv)
    saved = list(range(0x2000, 0x200d))
    cpu.r[2:15] = saved
    assert cpu.run(return_pc=saved[-1]) == 42
    assert cpu.r[2:15] == saved


def check_decks(td, objects):
    image, provider = td / "import", td / "provider.c"
    # Give the implementation separate names, so the static linker can't
    # accidentally bind the imports. The test loader supplies their addresses.
    provider.write_text(LIB.replace("sum", "dll_sum").replace("total", "dll_total"))
    records = [" IMPORT CODE64,'MATH','sum'", " IMPORT DATA64,MATH,total",
               " IMPORT CODE64,'UNUSED','unused'"]
    generated = td / "exports.x"
    private = td / "private.c"
    private.write_text('__attribute__((visibility("hidden"))) int private_data = 7;')
    run(CFABRIC, "--zos", "--link", "--side-deck=MATH", objects[1], private, "-o", generated)
    for invalid in ("BAD DLL", "BAD,DLL"):
        fails("invalid side-deck DLL", "--zos", "--link", "--side-deck=" + invalid,
              objects[1], "-o", td / "invalid.x")
    assert sorted(generated.read_text().splitlines()) == [
        " IMPORT CODE64,'MATH','sum'", " IMPORT DATA64,'MATH','total'"]
    text, binary = td / "math.x", td / "math.b"
    text.write_text("* math exports\n" + "\n".join(records) + "\n")
    binary.write_bytes("".join(s.ljust(80) for s in records).encode().translate(ZOS_TEXT))
    for deck in (text, binary, generated):
        run(CFABRIC, "--zos", "--link", objects[0], provider, deck, "-o", image)
        elf = Elf64(image.read_bytes())
        assert b"UNUSED" not in elf.section_data(".dynstr")
        tags = list(struct.iter_unpack(">QQ", elf.section_data(".dynamic")))
        assert sum(t == 1 for t, _ in tags) == 1 and (22, 0) in tags
        assert sorted(t for _, _, t, _ in struct.iter_unpack(
            ">QIIq", elf.section_data(".rela.dyn"))) == [19, 22]
        syms = {s["name"]: s["value"] for s in elf.symbols()}
        assert "sum" not in syms and "total" not in syms
        run_zos(elf, {"MATH": {"sum": syms["dll_sum"], "total": syms["dll_total"]}})
    # Exercise both direct PC-relative data access and an imported pointer.
    consumer = td / "data.c"
    consumer.write_text("extern int total; int *saved = &total;"
                        "int main(void) { return total + *saved + 22; }")
    run(CFABRIC, "--zos", "--link", consumer, provider, generated, "-o", image)
    elf = Elf64(image.read_bytes())
    syms = {s["name"]: s["value"] for s in elf.symbols()}
    run_zos(elf, {"MATH": {"total": syms["dll_total"]}})
    blank = td / "blank.x"
    for record in (b"@" * 80, b"\\@\x15"):
        blank.write_bytes(record)
        run(CFABRIC, "--zos", "--link", *objects, blank, "-o", image)
    # Static providers take precedence. No loader tables are needed.
    run(CFABRIC, "--zos", "--link", *objects, text, "-o", image)
    run_zos(Elf64(image.read_bytes()))
    fails("side decks require", "--arch=s390x", "--link", td / "main-linux.o", text, "-o", image)
    text.write_text(" IMPORT DATA64,MATH,sum\n IMPORT DATA64,MATH,total\n")
    fails("incompatible IMPORT", "--zos", "--link", objects[0], text, "-o", image)
    fails("conflicting IMPORT", "--zos", "--link", objects[0], text, binary, "-o", image)
    text.write_text(" IMPORT CODE,MATH,sum\n")
    fails("expected IMPORT CODE64", "--zos", "--link", objects[0], text, "-o", image)
    print("ok: ASCII and EBCDIC side decks, simulated DLL binding, static overrides and errors")


def check_program(td):
    sources = [td / "main.c", td / "sum.c"]
    for path, code in zip(sources, [MAIN, LIB]):
        path.write_text(code)
    objects = {}
    for os_name in ("linux", "zos"):
        fails("s390x static linking does not support -g", "--target=s390x-" + os_name,
              "--link", "-g", *sources, "-o", td / "bad")
        objects[os_name] = []
        for source in sources:
            obj = td / (source.stem + "-" + os_name + ".o")
            run(CFABRIC, "--target=s390x-" + os_name, "-c", source, "-o", obj)
            objects[os_name].append(obj)
    check_linux(td, sources, objects["linux"])
    check_zos(td, objects["zos"])
    check_decks(td, objects["zos"])
    out = td / "bad"
    fails("undefined symbol", "--arch=s390x", "--link", objects["linux"][0], "-o", out)
    fails("missing", "--arch=s390x", "--link", "--entry=missing", *objects["linux"], "-o", out)
    fails("expected an s390x-zos", "--zos", "--link", *objects["linux"], "-o", out)
    fails("expected an s390x-linux", "--arch=s390x", "--link", *objects["zos"], "-o", out)
    fails("s390x supports Linux", "--target=s390x-linux", "--os=windows", "--print-target")
    assert not out.exists()


def check_entry(td):
    weak, strong, image = td / "weak.c", td / "strong.c", td / "entry"
    weak.write_text('__attribute__((weak)) int handler(void) { return 1; }')
    strong.write_text('__attribute__((visibility("hidden"))) int handler(void) { return 2; }')
    run(CFABRIC, "--zos", "--link", "--entry", "handler", "--gc-sections",
        weak, strong, "-o", image)
    elf = Elf64(image.read_bytes())
    entry, = struct.unpack_from(">Q", elf.data, 24)
    handler, = [s for s in elf.symbols() if s["name"] == "handler"]
    assert handler["info"] == 0x12 and handler["visibility"] == 2
    assert handler["value"] == entry == 0x1000000
    print("ok: explicit z/OS entry, strong definition over weak and hidden visibility")


def check_slots(td):
    src, obj, image = td / "slots.c", td / "slots.o", td / "slots"
    src.write_text("int a=123; int *slots[]={&a,&a,&a}; int main(void) { return 0; }")
    run(CFABRIC, "--arch=s390x", "-c", src, "-o", obj)
    data = bytearray(obj.read_bytes())
    elf = Elf64(data)
    rela = elf.by_name(".rela.data")
    assert rela["size"] == 3 * 24
    for i, typ in enumerate((10, 11, 12)):  # GLOB_DAT, JMP_SLOT and RELATIVE
        at = rela["off"] + i * 24
        sym, = struct.unpack_from(">I", data, at + 8)
        struct.pack_into(">IIq", data, at + 8, 0 if typ == 12 else sym, typ, i * 8)
    obj.write_bytes(data)
    run(CFABRIC, "--arch=s390x", "--link", obj, "-o", image)
    linked = Elf64(image.read_bytes())
    syms = {s["name"]: s["value"] for s in linked.symbols()}
    base, = struct.unpack_from(">Q", linked.data, 64 + 56 + 16)
    assert struct.unpack_from(">QQQ", linked.section_data(".data"), syms["slots"] - base) == (
        syms["a"], syms["a"] + 8, 0x1000010)
    struct.pack_into(">I", data, rela["off"] + 8, sym)
    struct.pack_into(">I", data, rela["off"] + 12, 12)
    obj.write_bytes(data)
    fails("requires symbol zero", "--arch=s390x", "--link", obj, "-o", image)
    assert image.read_bytes() == linked.data
    print("ok: static s390x slot relocations, relative base and failed link preserves output")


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
    fails("out-of-range", "--arch=s390x", "--link", "--defsym=small=256", helper, start, "-o", image)
    fails("misaligned", "--arch=s390x", "--link", "--defsym=helper=1",
          "--defsym=small=1", "--defsym=mydata=2", start, "-o", image)
    print("ok: LLVM s390x relocations and explicit _start")

    # Clang's seven-argument integer sum at -O1. Pin the instructions so
    # different LLVM optimizers do not change the required simulator subset.
    run(mc, "-triple=s390x-linux-gnu", "-filetype=obj", "-o", helper, input=b"""
        .text
        .globl sum
    sum:
        lg %r0,168(%r15)
        lg %r1,160(%r15)
        ar %r3,%r2
        ar %r3,%r4
        ar %r3,%r5
        ar %r3,%r6
        ar %r3,%r1
        ar %r3,%r0
        lgfr %r2,%r3
        br %r14
        .data
        .globl total
    total:
        .long 12
    """)
    run(CFABRIC, "--arch=s390x", "--link", td / "main-linux.o", helper, "-o", image)
    got = subprocess.run([sys.executable, SIM, image, "arg"], capture_output=True, input=b"")
    assert (got.returncode, got.stdout, got.stderr) == (42, b"A", b""), got
    print("ok: CFabric caller and LLVM-assembled seven-argument callee")


def main():
    with tempfile.TemporaryDirectory() as d:
        td = Path(d)
        check_program(td)
        check_entry(td)
        check_slots(td)
        check_llvm_objects(td)


if __name__ == "__main__":
    main()
