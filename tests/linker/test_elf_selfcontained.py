#!/usr/bin/env python3
"""Self-contained Linux ELF64/ELF32 executable writers (structural checks)."""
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
extern void _exit(int);
static void done(void) { puts("done"); }
int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
int main(int argc, char **argv) {
    if (argc < 0) _exit(1);
    if (atexit(done)) return 1;
    int v[3] = {3, 1, 2};
    qsort(v, 3, sizeof(int), cmp);
    char *p = malloc(16);
    strcpy(p, "elf");
    printf("%s %d %d %d\n", p, g, v[0], argc);
    free(p);
    return 0;
}
'''
    check_hidden_exports()
    cases = [
        ("aarch64-linux", 183, "/lib/ld-linux-aarch64.so.1", 1025),
        ("x86_64-linux", 62, "/lib64/ld-linux-x86-64.so.2", 6),
        ("riscv64-linux", 243, "/lib/ld-linux-riscv64-lp64d.so.1", 2),
    ]
    for target, machine, interp_want, reloc_type in cases:
        check_target(target, machine, interp_want, reloc_type, source)
        check_debug_target(target)
    with tempfile.TemporaryDirectory() as td:
        asm = os.path.join(td, "labels.s")
        obj = os.path.join(td, "labels.o")
        with open(asm, "w") as stream:
            stream.write(".text\n.globl first_entry\nfirst_entry: nop\n"
                         ".globl next_entry\nnext_entry: ret\n")
        subprocess.run([CF, "--target=aarch64-linux", "--gc-functions", "-c",
                        "-o", obj, asm], check=True)
        with open(obj, "rb") as stream:
            raw = stream.read()
        assert b"first_entry\0" in raw and b"next_entry\0" in raw
    check_x64_object()
    check_x64_assembly_symbols()
    check_x64_many_fixups()
    check_rv64_object()
    check_tls_targets()
    check_tls_dedup()
    check_i386_hosted()
    check_elf32_hosted()
    check_elf32_tls()
    print("[PASS] self-contained Linux ELF64 executables (aarch64, x86_64, riscv64)")
    return 0



def check_tls_dedup():
    """Repeated references share one GOT TLS index pair per symbol."""
    source = r"""
_Thread_local int slot = 1;
int f(void) { return ++slot; }
int g(void) { return slot; }
int h(void) { return slot + slot; }
"""
    # Force index growth and repeated lookups across functions. Imported
    # symbols and the definition above each need a distinct pair.
    imports = 32
    source += "".join(
        f"extern _Thread_local int imported{i};\n"
        f"int read{i}(void) {{ return imported{i}; }}\n"
        f"int bump{i}(void) {{ return ++imported{i}; }}\n"
        for i in range(imports)
    )
    cases = [
        ("x86_64-linux", 62, 16, 17),
        ("aarch64-linux", 183, 1028, 1029),
        ("riscv64-linux", 243, 7, 9),
    ]
    env = dict(os.environ, PATH="/nonexistent")
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "dedup.c")
        with open(src, "w") as f:
            f.write(source)
        for target, machine, mod_rel, off_rel in cases:
            out = os.path.join(td, target + ".so")
            r = subprocess.run([CF, "--target=" + target, "-shared", "-o", out, src],
                               env=env, capture_output=True, text=True)
            assert r.returncode == 0, (target, r.stderr)
            b = open(out, "rb").read()
            assert b[:5] == b"\x7fELF\x02" and struct.unpack_from("<H", b, 18)[0] == machine
            phoff = struct.unpack_from("<Q", b, 32)[0]
            phentsize, phnum = struct.unpack_from("<HH", b, 54)
            loads, dynamic = [], None
            for i in range(phnum):
                p_type, _, p_offset, p_vaddr, _, p_filesz, _, _ = \
                    struct.unpack_from("<IIQQQQQQ", b, phoff + i * phentsize)
                if p_type == 1:
                    loads.append((p_offset, p_vaddr, p_filesz))
                elif p_type == 2:
                    dynamic = (p_offset, p_filesz)
            assert dynamic is not None
            def v2o(addr):
                for off, va, sz in loads:
                    if va <= addr < va + sz:
                        return off + addr - va
                raise AssertionError(hex(addr))
            dyn = {}
            for i in range(0, dynamic[1], 16):
                tag, val = struct.unpack_from("<qQ", b, dynamic[0] + i)
                if tag == 0:
                    break
                dyn[tag] = val
            rela, relasz = v2o(dyn[7]), dyn[8]
            slots = {mod_rel: {}, off_rel: {}}
            for i in range(0, relasz, 24):
                addr, info, _ = struct.unpack_from("<QQq", b, rela + i)
                rtype, symbol = info & 0xffffffff, info >> 32
                if rtype in slots:
                    assert symbol not in slots[rtype], (target, rtype, symbol)
                    slots[rtype][symbol] = addr
            addresses = slots[mod_rel].values()
            assert len(addresses) == len(set(addresses)) == imports + 1, (target, slots)
            assert slots[off_rel] == {sym: addr + 8 for sym, addr in slots[mod_rel].items()}


def check_elf32_tls():
    """Hosted ELF32 TLS templates, initial-exec slots and general-dynamic pairs."""
    source = r"""
_Thread_local int t __attribute__((visibility("protected"))) = 5;
static _Thread_local int z;
_Thread_local int hidden __attribute__((visibility("hidden"))) = 7;
int main(void) { t += 3; z = 4; return t == 8 && z == 4 && hidden == 7 ? 0 : 1; }
"""
    env = dict(os.environ, PATH="/nonexistent")
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "tls.c")
        with open(src, "w") as f:
            f.write(source)
        other = os.path.join(td, "other.c")
        with open(other, "w") as f:
            # Same local index and name as z in the first unit.
            f.write("__thread int u = 9; static __thread int z = 13; "
                    "int sum(void) { return u + z; }")
        for target, machine, ie, mod, dtp in (("armv7-linux", 40, 19, 17, 18),
                                              ("riscv32-linux", 243, 10, 6, 8),
                                              ("i386-linux", 3, 14, 35, 36)):
            for mode, args in (("exe", ["--exe", src]), ("shared", ["-shared", src]),
                               ("multi", ["--link", "-shared", src, other])):
                out = os.path.join(td, f"{target}-{mode}")
                r = subprocess.run([CF, "--target=" + target] + ["-o", out] + args,
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, (target, mode, r.stderr)
                b = open(out, "rb").read()
                assert b[:5] == b"\x7fELF\x01" and struct.unpack_from("<H", b, 18)[0] == machine
                phoff = struct.unpack_from("<I", b, 28)[0]
                phentsize, phnum = struct.unpack_from("<HH", b, 42)
                loads, dynamic, tls = [], None, None
                for i in range(phnum):
                    p_type, p_offset, p_vaddr, _, p_filesz, p_memsz, _, _ = \
                        struct.unpack_from("<IIIIIIII", b, phoff + i * phentsize)
                    if p_type == 1:
                        loads.append((p_offset, p_vaddr, p_filesz))
                    elif p_type == 2:
                        dynamic = (p_offset, p_filesz)
                    elif p_type == 7:
                        tls = (p_offset, p_vaddr, p_filesz, p_memsz)
                assert tls is not None, (target, mode)
                assert tls[2] >= 8 and tls[3] >= tls[2], tls
                assert any(va <= tls[1] and tls[1] + tls[3] <= va + sz
                           for _, va, sz in loads), loads
                assert dynamic is not None
                def v2o(addr):
                    for off, va, sz in loads:
                        if va <= addr < va + sz:
                            return off + addr - va
                    raise AssertionError(hex(addr))
                tags = {}
                for i in range(0, dynamic[1], 8):
                    tag, val = struct.unpack_from("<iI", b, dynamic[0] + i)
                    if tag == 0:
                        break
                    tags[tag] = val
                # ARM and i386 shared libraries use REL. Other outputs use RELA.
                if mode != "exe" and machine in (40, 3):
                    rel_off, rel_sz = tags[17], tags[18]
                    stride = tags.get(19, 8) or 8
                else:
                    rel_off, rel_sz = tags[7], tags[8]
                    stride = tags.get(9, 12) or 12
                relocs, slots, values, names = {}, set(), set(), set()
                resolver = b"___tls_get_addr" if machine == 3 else b"__tls_get_addr"
                found_resolver = False
                for pos in range(0, rel_sz, stride):
                    addr, info = struct.unpack_from("<II", b, v2o(rel_off) + pos)
                    assert addr not in relocs, (target, mode, "overlapping relocations", hex(addr))
                    rtype, index = info & 0xff, info >> 8
                    relocs[addr] = (rtype, index)
                    if mode == "exe":
                        assert rtype not in (mod, dtp), (target, rtype)
                    else:
                        assert rtype != ie, (target, mode, rtype)
                    sym = v2o(tags[6]) + index * 16
                    name, offset, _, kind = struct.unpack_from("<IIIB", b, sym)
                    symbol = b[v2o(tags[5]) + name:].split(b"\0", 1)[0]
                    if symbol == resolver:
                        found_resolver = True
                    if rtype != (ie if mode == "exe" else mod):
                        continue
                    slots.add(addr)
                    assert kind & 15 == 6 and offset + 4 <= tls[2], (target, mode, kind, offset)
                    values.add(struct.unpack_from("<I", b, tls[0] + offset)[0])
                    if kind == 0x16:  # STB_GLOBAL | STT_TLS
                        names.add(symbol)
                        assert b[sym + 13] == (3 if symbol == b"t" else 0), symbol
                assert found_resolver == (mode != "exe"), (target, mode, resolver)
                assert values == ({5, 0, 7, 9, 13} if mode == "multi" else {5, 0, 7}), (target, mode, values)
                assert len(slots) == len(values), (target, mode, "duplicate TLS slots", slots)
                if mode != "exe":
                    assert names == ({b"t", b"u"} if mode == "multi" else {b"t"}), names
                    # Every module relocation has a matching offset for the same symbol.
                    offsets = {addr: idx for addr, (rtype, idx) in relocs.items() if rtype == dtp}
                    assert offsets == {addr + 4: relocs[addr][1] for addr in slots}, offsets
                if machine == 243:
                    # LUI/ADDI + load (IE), or AUIPC/ADDI + resolver call (GD).
                    used = set()
                    off, va, size = loads[0]
                    for pos in range(off, off + size - 15, 4):
                        prev, hi, lo, tail = struct.unpack_from("<IIII", b, pos)
                        if mode == "exe":
                            if prev != 0x20513 or tail != 0x5a583:
                                continue
                            assert hi & 0xfff == 0x5b7 and lo & 0xfffff == 0x58593
                            pc = 0
                        else:
                            if hi & 0xfff != 0x517 or tail & 0xfff != 0xef:
                                continue
                            assert lo & 0xfffff == 0x50513
                            pc = va + pos - off + 4
                        used.add(pc + (hi & ~0xfff) + (lo >> 20) - ((lo >> 31) << 12))
                    assert used == slots, (mode, used, slots)


def check_mips_object(td, target, endian):
    args = [CF, "--target=" + target]
    assert subprocess.check_output(args + ["--print-target"], text=True).strip() == "target=" + target
    src, obj = os.path.join(td, "m.c"), os.path.join(td, "m.o")
    with open(src, "w") as f:
        # Two ILP32 pointers share a word. Only the overridden entry loses
        # its first relocation, even with the designators out of order.
        f.write("int g[2]={0x12345678,42}; int *p[2]={[1]=&g[1],[0]=&g[1],[1]=&g[0]};"
                "int main(void){return *p[0];}")
    subprocess.check_call(args + ["-c", "-o", obj, src])
    raw = open(obj, "rb").read()
    assert struct.unpack_from(endian + "HH", raw, 16) == (1, 8)
    shoff, = struct.unpack_from(endian + "I", raw, 32)
    size, count, strings = struct.unpack_from(endian + "HHH", raw, 46)
    headers = [struct.unpack_from(endian + "10I", raw, shoff + i*size) for i in range(count)]
    names = raw[headers[strings][4]:]
    sections = {names[h[0]:].split(b"\0", 1)[0]: raw[h[4]:h[4]+h[5]] for h in headers}
    assert struct.unpack_from(endian + "4I", sections[b".data"]) == (0x12345678, 42, 4, 0)
    relocs = list(struct.iter_unpack(endian + "II", sections[b".rel.data"]))
    assert [(off, info & 255) for off, info in relocs] == [(8, 2), (12, 2)]  # R_MIPS_32
    off, hi, lo_off, lo = struct.unpack_from(endian + "4I", sections[b".rel.text.main"])
    assert (hi & 255, lo & 255, lo_off - off) == (5, 6, 4)
    assert struct.unpack_from(endian + "I", sections[b".text.main"], off)[0] >> 26 == 15  # lui


def check_elf32_hosted():
    """ARM32/RV32/PPC32/MIPS32/OR1K ELF32 hosted executables and shared libs."""
    targets = [
        ("armv7-linux", 40, "<", "/lib/ld-linux-armhf.so.3"),
        ("riscv32-linux", 243, "<", "/lib/ld-linux-riscv32-ilp32d.so.1"),
        ("powerpc-linux", 20, ">", "/lib/ld.so.1"),
        ("mips-linux", 8, ">", "/lib/ld.so.1"),
        ("mipsel-linux", 8, "<", "/lib/ld.so.1"),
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
            if machine == 8:
                # The entry stub starts with lw t0,0(sp). Check its import relocation too.
                base = load_ranges[0][0]
                assert struct.unpack_from(endian + "I", b, entry - base)[0] == 0x8fa80000
                assert struct.unpack_from(endian + "I", b, tags[7] - base + 4)[0] & 255 == 51
                check_mips_object(td, target, endian)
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



def check_hidden_exports():
    readelf = find_readelf()
    if not readelf:
        return
    with tempfile.TemporaryDirectory() as td:
        src, lib = os.path.join(td, "hidden.c"), os.path.join(td, "hidden.so")
        with open(src, "w") as stream:
            stream.write('int hidden_data __attribute__((visibility("hidden"))) = 7;'
                         '__attribute__((visibility("hidden"))) int secret(void){return hidden_data;}'
                         'int public_fn(void){return secret();}')
        for target in ("i386-linux", "x86_64-linux"):
            for flags in ([], ["--link"]):
                subprocess.check_call([CF, "--target=" + target, *flags, "-shared", "-o", lib, src])
                names = subprocess.check_output([readelf, "--dyn-syms", lib], text=True).split()
                if not names:
                    # GNU readelf needs the dynamic table for sectionless images.
                    names = subprocess.check_output([readelf, "-Ds", lib], text=True).split()
                assert "public_fn" in names and "secret" not in names and "hidden_data" not in names, names


def find_readelf():
    found = shutil.which("llvm-readelf") or shutil.which("readelf")
    if not found:
        for cand in ("/opt/homebrew/opt/llvm/bin/llvm-readelf",
                     "/usr/local/opt/llvm/bin/llvm-readelf"):
            if os.path.exists(cand):
                return cand
    return found


def check_rv64_object():
    readelf = find_readelf()
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "o.c")
        obj = os.path.join(td, "o.o")
        with open(src, "w") as f:
            # Use an actual external symbol for the GOT relocation. The
            # compiler can inline add() and address local data directly.
            f.write("extern int bonus;\nint g = 7;\nstatic int s = 3;\nint arr[2] = {1, 2};\n"
                    "const char *name = \"rv64\";\n"
                    "int add(int a, int b) { return a + b + g + s; }\n"
                    "int (*fp)(int, int) = add;\n"
                    "int main(void) { return add(arr[0], arr[1]) + fp(1, 2) + bonus"
                    " + (name[0] == 'r' ? 0 : 10); }\n")
        env = dict(os.environ, PATH="/nonexistent")
        r = subprocess.run([CF, "--target=riscv64-linux", "-c", "-o", obj, src],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        b = open(obj, "rb").read()
        assert b[:5] == b"\x7fELF\x02" and b[5] == 1
        e_type, e_mach = struct.unpack_from("<HH", b, 16)
        assert e_type == 1 and e_mach == 243, (e_type, e_mach)
        e_flags = struct.unpack_from("<I", b, 48)[0]
        assert e_flags & 4, hex(e_flags)  # double-float ABI
        shoff = struct.unpack_from("<Q", b, 40)[0]
        shentsize, shnum = struct.unpack_from("<HH", b, 58)
        assert shentsize == 64 and shnum == 14
        shdrs = []
        for i in range(shnum):
            sh = struct.unpack_from("<IIQQQQIIQQ", b, shoff + i * 64)
            shdrs.append(sh)
        # .text, .rodata, .data, .bss, .rela.text, .rela.data, .symtab
        assert shdrs[1][1] == 1 and shdrs[1][5] > 0      # PROGBITS .text
        assert shdrs[2][1] == 1 and shdrs[2][5] > 0      # PROGBITS .rodata
        assert shdrs[3][1] == 1 and shdrs[3][5] > 0      # PROGBITS .data
        assert shdrs[4][1] == 8                           # NOBITS .bss
        assert shdrs[5][1] == 4 and shdrs[5][9] == 24    # RELA rela.text
        assert shdrs[6][1] == 4 and shdrs[6][9] == 24    # RELA rela.data
        # .rela.text entries use standard RISC-V PC-relative relocations.
        assert shdrs[5][5] % 24 == 0 and shdrs[5][5] > 0
        assert shdrs[6][5] >= 24
        if readelf:
            ro = subprocess.run([readelf, "-Wr", obj], capture_output=True, text=True).stdout
            assert "R_RISCV_PCREL_HI20" in ro, ro
            assert "R_RISCV_PCREL_LO12_I" in ro, ro
            assert any("R_RISCV_GOT_HI20" in line and "bonus" in line for line in ro.splitlines()), ro
            assert any("R_RISCV_64" in line and "add" in line for line in ro.splitlines()), ro
            syms = subprocess.run([readelf, "-Ws", obj], capture_output=True, text=True).stdout
            assert "STT_TLS" not in syms and "FUNC" in syms and "main" in syms, syms
        # Self-contained native object linking (no external linker involved).
        env = dict(os.environ, PATH="/nonexistent")
        exe = os.path.join(td, "o.elf")
        r = subprocess.run([CF, "--target=riscv64-linux", "--link", "-o", exe, obj],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        eb = open(exe, "rb").read()
        assert eb[:5] == b"\x7fELF\x02" and eb[5] == 1
        assert struct.unpack_from("<HH", eb, 16) == (2, 243)
        assert struct.unpack_from("<Q", eb, 24)[0] != 0
        if readelf:
            # This executable has no section headers. GNU readelf needs -D to
            # follow PT_DYNAMIC, while llvm-readelf does so automatically.
            flags = "-Ws" if os.path.basename(readelf) == "llvm-readelf" else "-WDs"
            dyn = subprocess.check_output([readelf, flags, exe], text=True)
            assert {"main", "add"} <= set(dyn.split()), dyn
        libo = os.path.join(td, "o.so")
        r = subprocess.run([CF, "--target=riscv64-linux", "--link", "-shared",
                            "-o", libo, obj], env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        lb = open(libo, "rb").read()
        assert lb[:5] == b"\x7fELF\x02" and struct.unpack_from("<H", lb, 16)[0] == 3
        if readelf:
            dyn = subprocess.run([readelf, "-d", libo], capture_output=True, text=True).stdout
            assert "(RELA)" in dyn and "(RELASZ)" in dyn, dyn
        # RV64 DWARF: relocatable object sections/relocations and a linked
        # multi-TU executable with merged line information.
        r = subprocess.run([CF, "--target=riscv64-linux", "-g", "-c", "-o", obj, src],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        db = open(obj, "rb").read()
        assert b".debug_line\0" in db and b".rela.debug_line\0" in db
        if readelf:
            out = subprocess.run([readelf, "-Wr", obj], capture_output=True, text=True).stdout
            assert "R_RISCV_64" in out and "R_RISCV_32" in out, out
        d2 = os.path.join(td, "b.c")
        with open(d2, "w") as f:
            f.write("int add(int, int);\nint main(void) { return add(1, 2); }\n")
        dex = os.path.join(td, "dbg.elf")
        r = subprocess.run([CF, "--target=riscv64-linux", "--link", "-g", "-o", dex, src, d2],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        dwarf = shutil.which("llvm-dwarfdump") or shutil.which("dwarfdump")
        if dwarf:
            r = subprocess.run([dwarf, "--verify", dex], capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            r = subprocess.run([dwarf, "--debug-line", dex], capture_output=True, text=True)
            assert r.returncode == 0 and "o.c" in r.stdout and "b.c" in r.stdout, r.stdout
        # Optional end-to-end link + QEMU system smoke test when a bare-metal
        # RISC-V toolchain and emulator are installed.
        asm = shutil.which("riscv64-elf-as")
        ld = shutil.which("riscv64-elf-ld")
        qemu = shutil.which("qemu-system-riscv64")
        if asm and ld and qemu:
            st = os.path.join(td, "start.S")
            sto = os.path.join(td, "start.o")
            elf = os.path.join(td, "rt.elf")
            lds = os.path.join(td, "link.ld")
            with open(st, "w") as f:
                f.write(".section .text.start\n.globl _start\n_start:\n"
                        " la sp, stack_top\n call main\n li t0, 0x10000000\n"
                        " addi t1, a0, 48\n sb t1, 0(t0)\n li t2, 10\n sb t2, 0(t0)\n"
                        "1: j 1b\n.data\n.globl bonus\nbonus: .word 10\n"
                        ".section .bss\n.align 4\n.space 4096\nstack_top:\n")
            with open(lds, "w") as f:
                f.write("ENTRY(_start)\nSECTIONS {\n . = 0x80000000;\n"
                        " .text : { *(.text.start) *(.text .text.*) }\n"
                        " .rodata : { *(.rodata .rodata.*) }\n"
                        " .data : { *(.data .data.*) *(.sdata .sdata.*) }\n"
                        " .bss : { *(.bss .bss.*) *(.sbss .sbss.*) }\n}\n")
            r = subprocess.run([asm, "-march=rv64gc", "-mabi=lp64d", "-o", sto, st],
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            r = subprocess.run([ld, "-m", "elf64lriscv", "-T", lds, "-o", elf, sto, obj],
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            try:
                r = subprocess.run([qemu, "-M", "virt", "-bios", "none", "-m", "128",
                                    "-nographic", "-kernel", elf],
                                   capture_output=True, text=True, timeout=3)
                out = r.stdout
            except subprocess.TimeoutExpired as e:
                out = (e.stdout or b"").decode(errors="replace")
            assert "T" in out, out


def check_tls_targets():
    """PT_TLS, .tdata/.tbss, STT_TLS symbols and initial-exec relocations."""
    source = r"""
_Thread_local int tls_init = 6;
static _Thread_local int tls_zero;
extern _Thread_local int tls_ext;
_Thread_local int tls_hidden __attribute__((visibility("hidden")));
int read_hidden(void) { return tls_hidden; }
int step(void) { tls_zero++; return ++tls_init; }
int use_ext(void) { return ++tls_ext; }
int main(void) { return step() == 7 ? 0 : 1; }
"""
    cases = [
        ("x86_64-linux", 62, 18, {22}, (16, 17), {19}),
        ("aarch64-linux", 183, 1030, {541, 542}, (1028, 1029), {513, 514}),
        ("riscv64-linux", 243, 11, {21, 24}, (7, 9), {22}),
    ]
    env = dict(os.environ, PATH="/nonexistent")
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "tls.c")
        with open(src, "w") as f:
            f.write(source)
        def parse_image(path, want_machine, want_tlsrel, want_gd=None, no_static=False):
            b = open(path, "rb").read()
            assert b[:5] == b"\x7fELF\x02" and struct.unpack_from("<H", b, 18)[0] == want_machine
            phoff = struct.unpack_from("<Q", b, 32)[0]
            phentsize, phnum = struct.unpack_from("<HH", b, 54)
            loads, dynamic, tls = [], None, None
            for i in range(phnum):
                p_type, p_flags, p_offset, p_vaddr, _, p_filesz, p_memsz, p_align = \
                    struct.unpack_from("<IIQQQQQQ", b, phoff + i * phentsize)
                if p_type == 1:
                    loads.append((p_flags, p_offset, p_vaddr, p_filesz, p_memsz))
                elif p_type == 2:
                    dynamic = (p_offset, p_filesz)
                elif p_type == 7:
                    tls = (p_offset, p_vaddr, p_filesz, p_memsz, p_align)
            assert tls is not None, path
            toff, tva, tfsz, tmsz, talign = tls
            assert tfsz == 4 and tmsz >= 8 and talign >= 4, tls
            assert any(v <= tva and tva + tfsz <= v + fsz
                       for _, _, v, fsz, _ in loads), loads
            assert any(v <= tva and tva + tmsz <= v + ms for _, _, v, _, ms in loads), loads
            def v2o(addr):
                for _, off, vaddr, filesz, _ in loads:
                    if vaddr <= addr < vaddr + filesz:
                        return off + (addr - vaddr)
                raise AssertionError(hex(addr))
            doff, dsz = dynamic
            dyn = {}
            for i in range(0, dsz, 16):
                tag, val = struct.unpack_from("<qQ", b, doff + i)
                if tag == 0:
                    break
                dyn[tag] = val
            hash_off = v2o(dyn[4])
            nchain = struct.unpack_from("<I", b, hash_off + 4)[0]
            symtab = v2o(dyn[6])
            strtab = v2o(dyn[5])
            syms = {}
            for idx in range(1, nchain):
                st_name, st_info, st_other, st_shndx, st_value, st_size = \
                    struct.unpack_from("<IBBHQQ", b, symtab + idx * 24)
                end = b.index(b"\0", strtab + st_name)
                nm = b[strtab + st_name:end].decode()
                if nm == "tls_hidden":
                    assert (st_info >> 4) == 0 or st_other & 3 == 2, (path, nm, st_info, st_other)
                syms[nm] = (st_info & 0xf, st_shndx, st_value, st_size)
            ti = syms.get("tls_init")
            assert ti is not None and ti[0] == 6 and ti[1] != 0 and ti[2] == 0 and ti[3] in (0, 4), syms
            assert syms["tls_init"][1] != 0
            assert "tls_ext" in syms and syms["tls_ext"][0] == 6 and syms["tls_ext"][1] == 0, syms
            rela = v2o(dyn[7])
            relasz = dyn[8]
            tls_relocs = []
            gd_relocs = {want_gd[0]: [], want_gd[1]: []} if want_gd else {}
            for i in range(0, relasz, 24):
                r_offset, r_info, r_addend = struct.unpack_from("<QQq", b, rela + i)
                rtype = r_info & 0xffffffff
                if rtype == want_tlsrel:
                    v2o(r_offset)
                    tls_relocs.append((r_info >> 32, r_addend))
                if want_gd and rtype in gd_relocs:
                    v2o(r_offset)
                    gd_relocs[rtype].append((r_info >> 32, r_addend))
            if want_gd:
                # General-dynamic shared/PIC TLS uses a 16-byte GOT tls_index
                # pair filled by DTPMOD/DTPOFF relocations, not static TPOFF.
                assert len(tls_relocs) == 0, tls_relocs
                for pair in gd_relocs.values():
                    assert len(pair) >= 2, gd_relocs
                    assert any(sym > 0 for sym, _ in pair), pair
                if no_static:
                    assert not dyn.get(30, 0) & 0x10, dyn
            else:
                assert len(tls_relocs) >= 2, tls_relocs
                # At least one relocation resolves an imported TLS symbol by index.
                assert any(sym == nchain - 1 or sym > 0 for sym, _ in tls_relocs), tls_relocs
            return dyn

        for target, machine, tlsrel, obj_reloc_types, gd_types, gd_obj_types in cases:
            exe = os.path.join(td, target + ".exe")
            r = subprocess.run([CF, "--target=" + target, "--exe", "-o", exe, src],
                               env=env, capture_output=True, text=True)
            assert r.returncode == 0, (target, r.stderr)
            parse_image(exe, machine, tlsrel)

            lib = os.path.join(td, target + ".so")
            r = subprocess.run([CF, "--target=" + target, "-shared", "-o", lib, src],
                               env=env, capture_output=True, text=True)
            assert r.returncode == 0, (target, r.stderr)
            parse_image(lib, machine, tlsrel, gd_types, no_static=True)

            obj = os.path.join(td, target + ".o")
            r = subprocess.run([CF, "--target=" + target, "-c", "-o", obj, src],
                               env=env, capture_output=True, text=True)
            assert r.returncode == 0, (target, r.stderr)
            b = open(obj, "rb").read()
            shoff = struct.unpack_from("<Q", b, 40)[0]
            shentsize, shnum, shstrndx = struct.unpack_from("<HHH", b, 58)
            headers = [struct.unpack_from("<IIQQQQIIQQ", b, shoff + i * shentsize)
                       for i in range(shnum)]
            shstr = headers[shstrndx]
            shstr_data = b[shstr[4]:shstr[4] + shstr[5]]
            names = {}
            for i, sh in enumerate(headers):
                end = shstr_data.index(b"\0", sh[0])
                names[shstr_data[sh[0]:end].decode()] = (i, sh)
            assert names[".tdata"][1][1] == 1 and names[".tdata"][1][2] & 0x400
            assert names[".tbss"][1][1] == 8 and names[".tbss"][1][2] & 0x400
            assert names[".tdata"][1][5] == 4 and names[".tbss"][1][5] >= 4
            symsec = [sh for sh in headers if sh[1] == 2][0]
            symtab = [struct.unpack_from("<IBBHQQ", b, symsec[4] + i * 24)
                      for i in range(symsec[5] // 24)]
            strsec = headers[symsec[6]]
            strtab = b[strsec[4]:strsec[4] + strsec[5]]
            syms = {}
            for st_name, info, other, shndx, value, size in symtab:
                end = strtab.index(b"\0", st_name)
                syms[strtab[st_name:end].decode()] = (info & 0xf, shndx, value, size)
            assert syms["tls_init"][0] == 6 and syms["tls_init"][1] == names[".tdata"][0]
            tls_syms = [v for v in syms.values() if v[0] == 6]
            assert any(v[1] == names[".tdata"][0] for v in tls_syms), tls_syms
            assert any(v[1] == names[".tbss"][0] for v in tls_syms), tls_syms
            rela_text = names[".rela.text"][1]
            reloc_types = set()
            for off in range(0, rela_text[5], 24):
                info = struct.unpack_from("<QQq", b, rela_text[4] + off)[1]
                reloc_types.add(info & 0xffffffff)
            assert obj_reloc_types <= reloc_types, (target, reloc_types)

            linked = os.path.join(td, target + ".linked")
            r = subprocess.run([CF, "--target=" + target, "--link", "-o", linked, obj],
                               env=env, capture_output=True, text=True)
            assert r.returncode == 0, (target, "object link", r.stderr)
            parse_image(linked, machine, tlsrel)

            # -fPIC objects use general-dynamic TLS and can be linked into
            # either an executable or a shared library.
            pic_obj = os.path.join(td, target + ".pic.o")
            r = subprocess.run([CF, "--target=" + target, "-fPIC", "-c", "-o", pic_obj, src],
                               env=env, capture_output=True, text=True)
            assert r.returncode == 0, (target, "PIC object", r.stderr)
            pb = open(pic_obj, "rb").read()
            pshoff = struct.unpack_from("<Q", pb, 40)[0]
            pshent = struct.unpack_from("<H", pb, 58)[0]
            pshnum, pshstr = struct.unpack_from("<HH", pb, 60)
            phdrs = [struct.unpack_from("<IIQQQQIIQQ", pb, pshoff + i * pshent)
                     for i in range(pshnum)]
            pstr = phdrs[pshstr]
            pstr_data = pb[pstr[4]:pstr[4] + pstr[5]]
            prela = None
            for ph in phdrs:
                end = pstr_data.index(b"\0", ph[0])
                if pstr_data[ph[0]:end] == b".rela.text":
                    prela = ph
            ptypes = set()
            for off in range(0, prela[5], 24):
                info = struct.unpack_from("<QQq", pb, prela[4] + off)[1]
                ptypes.add(info & 0xffffffff)
            assert gd_obj_types <= ptypes, (target, ptypes)

            pic_exe = os.path.join(td, target + ".pic.exe")
            r = subprocess.run([CF, "--target=" + target, "--link", "-o", pic_exe, pic_obj],
                               env=env, capture_output=True, text=True)
            assert r.returncode == 0, (target, "PIC executable link", r.stderr)
            parse_image(pic_exe, machine, tlsrel, gd_types)
            pic_so = os.path.join(td, target + ".pic.so")
            r = subprocess.run([CF, "--target=" + target, "--link", "-shared", "-o",
                                pic_so, pic_obj], env=env, capture_output=True, text=True)
            assert r.returncode == 0, (target, "PIC shared link", r.stderr)
            parse_image(pic_so, machine, tlsrel, gd_types, no_static=True)


        # TLS templates requiring a pointer relocation must be diagnosed
        # on paths without support, never silently replaced with null.
        ptr = os.path.join(td, "pointer.c")
        with open(ptr, "w") as f:
            f.write("int v; __thread int *p = &v; int main(void) { return !p; }")
        for target, *_ in cases:
            cmd = [CF, "--target=" + target, "-o", os.path.join(td, "image")]
            for mode in ("--exe", "--link", "-shared"):
                r = subprocess.run(cmd + [mode, ptr], env=env, capture_output=True, text=True)
                if target == "x86_64-linux" and mode != "--link":
                    assert not r.returncode, r
                else:
                    assert r.returncode and "TLS template" in r.stderr, r
            if target != "riscv64-linux":
                obj = ptr + ".o"
                subprocess.run([CF, "--target=" + target, "-c", "-o", obj, ptr], env=env, check=True)
                r = subprocess.run(cmd + ["--link", obj], env=env, capture_output=True, text=True)
                assert r.returncode and "TLS template" in r.stderr, r

        # A compiler can fold the GOT load into the add to the thread pointer.
        clang = shutil.which("clang")
        if clang:
            asm = os.path.join(td, "ie.s")
            with open(asm, "w") as f:
                f.write(".globl where\nwhere:\n movq %fs:0, %rax\n"
                        " addq named@gottpoff(%rip), %rax\n ret\n")
            obj, lib = asm + ".o", asm + ".so"
            r = subprocess.run([clang, "--target=x86_64-linux", "-c", "-o", obj, asm],
                               capture_output=True)
            if r.returncode == 0:
                subprocess.run([CF, "--target=x86_64-linux", "--link", "-shared", "-o",
                                lib, obj], env=env, check=True)
                assert bytes.fromhex("64 48 8b 04 25 00 00 00 00 48 03 05") in open(lib, "rb").read()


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


def check_x64_many_fixups():
    """Keep more than 16,384 call sites pending until the image is laid out."""
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "calls.c")
        exe = os.path.join(td, "calls")
        with open(src, "w") as f:
            f.write("int step(void) { return 0; }\n")
            for i in range(165):
                f.write("int run%d(void) {" % i + "step();" * 100 + "return 0;}\n")
            f.write("int main(void) { return run164(); }\n")
        subprocess.run([CF, "--target=x86_64-linux", "-o", exe, src],
                       env=dict(os.environ, PATH="/nonexistent", CF_NO_OPT="1"), check=True)
        with open(exe, "rb") as f:
            assert f.read(4) == b"\x7fELF"


def check_x64_assembly_symbols():
    prefix = "symbol_" + "x" * 64
    with tempfile.TemporaryDirectory() as td:
        src, obj = os.path.join(td, "labels.s"), os.path.join(td, "labels.o")
        with open(src, "w") as f:
            f.write(f".text\n.globl {prefix}_a\n.hidden {prefix}_a\n{prefix}_a:\n"
                    f"call {prefix}_b\nret\n.data\nlocal:\n.quad {prefix}_b\n.quad {prefix}_c\n")
        subprocess.run([CF, "--target=x86_64-linux", "-c", "-o", obj, src], check=True)
        with open(obj, "rb") as f:
            data = f.read()
        for suffix in ("a", "b", "c"):
            assert f"{prefix}_{suffix}\0".encode() in data
        readelf = find_readelf()
        if readelf:
            relocs = subprocess.check_output([readelf, "-Wr", obj], text=True)
            assert relocs.count(prefix + "_b") == 2 and relocs.count(prefix + "_c") == 1, relocs
            symbols = subprocess.check_output([readelf, "-Ws", obj], text=True)
            assert any("GLOBAL" in line and "HIDDEN" in line and prefix + "_a" in line
                       for line in symbols.splitlines()), symbols


def check_x64_object():
    readelf = find_readelf()
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "obj.c")
        obj = os.path.join(td, "obj.o")
        with open(src, "w") as f:
            f.write("#include <stdio.h>\nstatic int g = 3;\nint f(int x) { return x + g; }\n"
                    "int main(void) { printf(\"%d\\n\", f(2)); return 0; }\n")
        r = subprocess.run([CF, "--target=x86_64-linux", "-c", "-o", obj, src],
                           env=dict(os.environ, PATH="/nonexistent"), capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        b = open(obj, "rb").read()
        assert b[:4] == b"\x7fELF" and b[4] == 2 and struct.unpack_from("<H", b, 16)[0] == 1
        shoff = struct.unpack_from("<Q", b, 40)[0]
        shentsize, shnum = struct.unpack_from("<HH", b, 58)
        sections = [struct.unpack_from("<IIQQQQIIQQ", b, shoff + i * shentsize)
                    for i in range(shnum)]
        symtab, = [sh for sh in sections if sh[1] == 2]  # SHT_SYMTAB
        off, size, _, first_global, _, entsize = symtab[4:]
        assert entsize == 24 and b[off:off + entsize] == bytes(entsize)
        assert 1 < first_global < size // entsize
        for i in range(size // entsize):
            binding = b[off + i * entsize + 4] >> 4
            assert (binding == 0) == (i < first_global), (i, binding, first_global)
        if readelf:
            out = subprocess.check_output([readelf, "-Wr", obj], text=True)
            assert "R_X86_64_GOTPCREL" in out and "R_X86_64_PC32" in out, out

        # Both TLS and DWARF need relocations even without a host assembler.
        with open(src, "w") as f:
            f.write("_Thread_local int slot = 6;\nint step(void) { return ++slot; }\n")
        r = subprocess.run([CF, "--target=x86_64-linux", "-g", "-c", "-o", obj, src],
                           env=dict(os.environ, PATH="/nonexistent"), capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        b = open(obj, "rb").read()
        assert b".tdata\0" in b and b".rela.debug_line\0" in b
        if readelf:
            out = subprocess.check_output([readelf, "-Wr", obj], text=True)
            assert any("R_X86_64_GOTTPOFF" in line and "slot" in line for line in out.splitlines()), out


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
        assert all(f & 2 or filesz == memsz for f, _, _, filesz, memsz in loads)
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
        for want in ("printf", "malloc", "free", "qsort", "strcpy", "__libc_start_main", "_exit"):
            assert want in got_names, (want, got_names)
        # glibc's atexit lives in libc_nonshared.a, outside the dynamic ABI.
        assert "__cxa_atexit" in got_names and "atexit" not in got_names, got_names
        for addr, _ in got_relocs:
            v2o(addr)  # GOT slots must lie in a file-backed load segment.

        # A fresh --link output must also be runnable without a separate chmod.
        helper = os.path.join(td, "helper.c")
        linked = os.path.join(td, "linked")
        with open(helper, "w") as f:
            f.write("int helper(void) { return 42; }\n")
        with open(src, "w") as f:
            f.write("int helper(void); int main(void) { return helper() != 42; }\n")
        r = subprocess.run([CF, "--target=" + target, "--link", "-o", linked, src, helper],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        assert os.stat(linked).st_mode & 0o100, target
    return 0


if __name__ == "__main__":
    sys.exit(main())
