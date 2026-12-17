#!/usr/bin/env python3
"""Self-contained Linux AArch64 ELF64 executable writer (structural checks)."""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def main():
    if not os.path.exists(CF):
        print("[SKIP] cfabric not built")
        return 0
    source = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int g = 5;
int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
int main(int argc, char **argv) {
    int v[3] = {3, 1, 2};
    qsort(v, 3, sizeof(int), cmp);
    char *p = malloc(16);
    strcpy(p, "elf");
    printf("%s %d %d %d\n", p, g, v[0], argc);
    free(p);
    return 0;
}
'''
    cases = [
        ("aarch64-linux", 183, "/lib/ld-linux-aarch64.so.1", 1025),
        ("x86_64-linux", 62, "/lib64/ld-linux-x86-64.so.2", 6),
    ]
    for target, machine, interp_want, reloc_type in cases:
        check_target(target, machine, interp_want, reloc_type, source)
        check_debug_target(target)
    check_x64_object()
    check_i386_hosted()
    check_elf32_hosted()
    print("[PASS] self-contained Linux ELF64 executables (aarch64, x86_64)")
    return 0



def check_elf32_hosted():
    """ARM32/RV32/PPC32/MIPS32/OR1K ELF32 hosted executables and shared libs."""
    targets = [
        ("armv7-linux", 40, "<", "/lib/ld-linux-armhf.so.3"),
        ("riscv32-linux", 243, "<", "/lib/ld-linux-riscv32-ilp32d.so.1"),
        ("powerpc-linux", 20, ">", "/lib/ld.so.1"),
        ("mips-linux", 8, ">", "/lib/ld.so.1"),
        ("or1k-linux", 92, ">", "/lib/ld.so.1"),
    ]
    src_text = ('#include <stdio.h>\nint g = 5;\n'
                'int add(int a, int b) { return a + b + g; }\n'
                'int main(void) { printf("%d\\n", add(2, 3)); return 0; }\n')
    lib_text = ('int g = 4;\nint add(int a, int b) { return a + b + g; }\n'
                'int (*fp)(int, int) = add;\nint apply(int a, int b) { return fp(a, b); }\n')
    env = dict(os.environ, PATH="/nonexistent")
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "h.c")
        lib = os.path.join(td, "l.c")
        with open(src, "w") as f: f.write(src_text)
        with open(lib, "w") as f: f.write(lib_text)
        for target, machine, endian, interp_want in targets:
            exe = os.path.join(td, target)
            r = subprocess.run([CF, "--target=" + target, "--exe", "-o", exe, src],
                               env=env, capture_output=True, text=True)
            assert r.returncode == 0, (target, r.stderr)
            b = open(exe, "rb").read()
            assert b[:5] == b"\x7fELF\x01" and b[6] == 1, target
            assert b[5] == (2 if endian == ">" else 1), target
            e_type, e_mach = struct.unpack_from(endian + "HH", b, 16)
            assert e_type == 2 and e_mach == machine, (target, e_type, e_mach)
            entry = struct.unpack_from(endian + "I", b, 24)[0]
            phoff = struct.unpack_from(endian + "I", b, 28)[0]
            phentsize, phnum = struct.unpack_from(endian + "HH", b, 42)
            assert phoff == 52 and phentsize == 32 and phnum == 5, (target, phoff, phnum)
            interp = None
            load_ranges = []
            dyn = None
            for i in range(phnum):
                p_type, poff, va, pa, fsz, msz, flags, align = \
                    struct.unpack_from(endian + "IIIIIIII", b, phoff + i * 32)
                if p_type == 1:
                    load_ranges.append((va, fsz))
                elif p_type == 3:
                    interp = b[poff:poff + fsz].rstrip(b"\0").decode()
                elif p_type == 2:
                    dyn = (poff, fsz)
            assert interp == interp_want, (target, interp)
            assert dyn and any(va <= entry < va + fsz for va, fsz in load_ranges)
            tags = {}
            for off in range(dyn[0], dyn[0] + dyn[1], 8):
                tag, val = struct.unpack_from(endian + "ii", b, off)
                if tag == 0: break
                tags[tag] = val
            assert 1 in tags and 4 in tags and 5 in tags and 6 in tags and 7 in tags, (target, tags)
            # Multi-TU executable.
            a = os.path.join(td, target + "-a.c"); bb = os.path.join(td, target + "-b.c")
            with open(a, "w") as f:
                f.write("int g = 5;\nint add(int a, int b) { return a + b + g; }\n")
            with open(bb, "w") as f:
                f.write('#include <stdio.h>\nextern int g;\nint add(int, int);\n'
                        'int main(void) { printf("%d %d\\n", add(2, 3), g); return 0; }\n')
            multi = os.path.join(td, target + "-multi")
            r = subprocess.run([CF, "--target=" + target, "--link", "-o", multi, a, bb],
                               env=env, capture_output=True, text=True)
            assert r.returncode == 0, (target, r.stderr)
            mb = open(multi, "rb").read()
            assert mb[:4] == b"\x7fELF" and mb[4] == 1 and \
                struct.unpack_from(endian + "H", mb, 18)[0] == machine
            # Shared library (single and multi TU).
            for label, cmd in (
                ("single", [CF, "--target=" + target, "-shared", "-o", td + "/sh.so", lib]),
                ("multi", [CF, "--target=" + target, "--link", "-shared", "-o", td + "/sh.so", lib]),
            ):
                r = subprocess.run(cmd, env=env, capture_output=True, text=True)
                assert r.returncode == 0, (target, label, r.stderr)
                sb = open(td + "/sh.so", "rb").read()
                assert sb[:4] == b"\x7fELF" and sb[4] == 1 and sb[5] == b[5]
                st, sm = struct.unpack_from(endian + "HH", sb, 16)
                assert st == 3 and sm == machine, (target, label, st, sm)
                sphoff = struct.unpack_from(endian + "I", sb, 28)[0]
                sphent, sphnum = struct.unpack_from(endian + "HH", sb, 42)
                assert sphoff == 52 and sphent == 32 and sphnum == 4
                sdynamic = None
                for i in range(sphnum):
                    p_type, poff, va, pa, fsz, msz, flags, align = \
                        struct.unpack_from(endian + "IIIIIIII", sb, sphoff + i * 32)
                    if p_type == 2: sdynamic = (poff, fsz)
                assert sdynamic
                stags = {}
                for off in range(sdynamic[0], sdynamic[0] + sdynamic[1], 8):
                    tag, val = struct.unpack_from(endian + "ii", sb, off)
                    if tag == 0: break
                    stags[tag] = val
                assert stags.get(1) and 14 in stags and 4 in stags and 6 in stags, (target, stags)
    # IA-32 shared library structural check.
    with tempfile.TemporaryDirectory() as td:
        lib = os.path.join(td, "lib.c"); out = os.path.join(td, "sh.so")
        with open(lib, "w") as f: f.write(lib_text)
        r = subprocess.run([CF, "--target=i386-linux", "-shared", "-o", out, lib],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        b = open(out, "rb").read()
        assert b[:5] == b"\x7fELF\x01" and struct.unpack_from("<H", b, 16)[0] == 3
        assert struct.unpack_from("<H", b, 18)[0] == 3
        phnum = struct.unpack_from("<H", b, 44)[0]
        assert phnum == 4


def check_i386_hosted():
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "h.c")
        exe = os.path.join(td, "h")
        with open(src, "w") as f:
            f.write('#include <stdio.h>\nint main(int argc, char **argv) {\n'
                    '    printf("i386 %d\\n", argc);\n    return 0;\n}\n')
        env = dict(os.environ, PATH="/nonexistent")
        r = subprocess.run([CF, "--target=i386-linux", "--exe", "-o", exe, src],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        b = open(exe, "rb").read()
        assert b[:4] == b"\x7fELF" and b[4] == 1 and b[5] == 1
        assert struct.unpack_from("<H", b, 16)[0] == 2
        assert struct.unpack_from("<H", b, 18)[0] == 3
        # Program headers point at the i386 loader and dynamic section.
        phoff = struct.unpack_from("<I", b, 28)[0]
        phnum = struct.unpack_from("<H", b, 44)[0]
        interp = None
        dynamic = None
        for i in range(phnum):
            ptype, poff, va, pa, fsz, msz, flags, align = \
                struct.unpack_from("<IIIIIIII", b, phoff + i * 32)
            if ptype == 3:
                interp = b[poff:poff + fsz].rstrip(b"\0").decode()
            elif ptype == 2:
                dynamic = (poff, fsz)
        assert interp == "/lib/ld-linux.so.2", interp
        assert dynamic
        dyn = {}
        doff, dsz = dynamic
        for i in range(0, dsz, 8):
            tag, val = struct.unpack_from("<II", b, doff + i)
            if tag == 0: break
            dyn[tag] = val
        assert 1 in dyn and 6 in dyn and 7 in dyn
        # A two-TU executable resolves internal calls and keeps libc imports.
        a = os.path.join(td, "a.c"); bb = os.path.join(td, "b.c")
        with open(a, "w") as f:
            f.write("int g = 5;\nint add(int a, int b) { return a + b + g; }\n")
        with open(bb, "w") as f:
            f.write('#include <stdio.h>\nextern int g;\nint add(int, int);\n'
                    'int main(void) { printf("%d %d\\n", add(2, 3), g); return 0; }\n')
        multi = os.path.join(td, "multi")
        r = subprocess.run([CF, "--target=i386-linux", "--link", "-o", multi, a, bb],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        mb = open(multi, "rb").read()
        assert mb[:4] == b"\x7fELF" and mb[4] == 1


def check_x64_object():
    readelf = shutil.which("llvm-readelf") or shutil.which("readelf")
    if not readelf:
        return
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "obj.c")
        obj = os.path.join(td, "obj.o")
        with open(src, "w") as f:
            f.write("#include <stdio.h>\nint g = 3;\nint f(int x) { return x + g; }\n"
                    "int main(void) { printf(\"%d\\n\", f(2)); return 0; }\n")
        r = subprocess.run([CF, "--target=x86_64-linux", "-c", "-o", obj, src],
                           env=dict(os.environ, PATH="/nonexistent"), capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        b = open(obj, "rb").read()
        assert b[:4] == b"\x7fELF" and b[4] == 2 and struct.unpack_from("<H", b, 16)[0] == 1
        out = subprocess.run([readelf, "--relocations", obj], capture_output=True, text=True).stdout
        assert "R_X86_64_GOTPCREL" in out and "R_X86_64_PC32" in out, out


def check_debug_target(target):
    import shutil
    dwarf = shutil.which("llvm-dwarfdump") or shutil.which("dwarfdump")
    if not dwarf:
        return
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "main.c")
        exe = os.path.join(td, "app")
        cmp = os.path.join(td, "app.dbg")
        with open(src, "w") as f:
            f.write("int add(int n) {\n    return n + 4;\n}\n"
                    "int main(void) {\n    int v = add(1);\n    return v - 5;\n}\n")
        env = dict(os.environ, PATH="/nonexistent")
        r = subprocess.run([CF, "--target=" + target, "--exe", "-g", "-o", exe, src],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([dwarf, "--verify", exe], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([dwarf, "--debug-line", exe], capture_output=True, text=True)
        assert r.returncode == 0 and "main.c" in r.stdout, r.stdout
        r = subprocess.run([CF, "--target=" + target, "--exe", "-g",
                            f"--debug-file={cmp}", "-o", exe, src],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        assert b".debug_line" not in open(exe, "rb").read()
        r = subprocess.run([dwarf, "--verify", cmp], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([dwarf, "--debug-line", cmp], capture_output=True, text=True)
        assert r.returncode == 0 and "main.c" in r.stdout, r.stdout


def check_target(target, want_machine, want_interp, reloc_type, source):
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "main.c")
        exe = os.path.join(td, "app")
        with open(src, "w") as f:
            f.write(source)
        env = dict(os.environ, PATH="/nonexistent")
        r = subprocess.run([CF, "--target=" + target, "--exe", "-o", exe, src],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        b = open(exe, "rb").read()
        assert b[:4] == b"\x7fELF" and b[4] == 2 and b[5] == 1
        e_type, e_machine = struct.unpack_from("<HH", b, 16)
        assert e_type == 2 and e_machine == want_machine, (e_type, e_machine)
        entry = struct.unpack_from("<Q", b, 24)[0]
        phoff = struct.unpack_from("<Q", b, 32)[0]
        phentsize, phnum = struct.unpack_from("<HH", b, 54)
        assert phentsize == 56 and phnum >= 4
        loads = []
        interp = None
        dynamic = None
        for i in range(phnum):
            p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = \
                struct.unpack_from("<IIQQQQQQ", b, phoff + i * phentsize)
            if p_type == 1:
                loads.append((p_flags, p_offset, p_vaddr, p_filesz, p_memsz))
            elif p_type == 3:
                interp = b[p_offset:p_offset + p_filesz].rstrip(b"\0").decode()
            elif p_type == 2:
                dynamic = (p_offset, p_filesz)
        assert interp == want_interp, interp
        assert dynamic and len(loads) >= 2
        assert any(f & 1 for f, *_ in loads) and any(f & 2 for f, *_ in loads)
        assert any(v <= entry < v + filesz for _, _, v, filesz, _ in loads)

        def v2o(addr):
            for flags, off, vaddr, filesz, memsz in loads:
                if vaddr <= addr < vaddr + filesz:
                    return off + (addr - vaddr)
            raise AssertionError(f"unmapped address {addr:#x}")

        dyn = {}
        off, size = dynamic
        for i in range(0, size, 16):
            tag, val = struct.unpack_from("<qQ", b, off + i)
            if tag == 0:
                break
            dyn[tag] = val
        assert dyn.get(1), "missing DT_NEEDED"
        strtab = v2o(dyn[5])
        strsz = dyn[10]
        symtab = v2o(dyn[6])
        syment = dyn[11]
        assert syment == 24
        # Verify every dynamic relocation names an imported symbol.
        rela = v2o(dyn[7])
        relasz = dyn[8]
        assert relasz % 24 == 0
        got_relocs = []
        for i in range(0, relasz, 24):
            r_offset, r_info, r_addend = struct.unpack_from("<QQq", b, rela + i)
            sym = r_info >> 32
            rtype = r_info & 0xffffffff
            assert rtype == reloc_type and r_addend == 0, (rtype, r_addend)
            st_name = struct.unpack_from("<I", b, symtab + sym * 24)[0]
            end = b.index(b"\0", strtab + st_name)
            name = b[strtab + st_name:end].decode()
            assert name and name != "libc.so.6"
            got_relocs.append((r_offset, name))
        got_names = {n for _, n in got_relocs}
        for want in ("printf", "malloc", "free", "qsort", "strcpy", "__libc_start_main"):
            assert want in got_names, (want, got_names)
        for addr, _ in got_relocs:
            v2o(addr)  # GOT slots must lie in a file-backed load segment.
    return 0


if __name__ == "__main__":
    sys.exit(main())
