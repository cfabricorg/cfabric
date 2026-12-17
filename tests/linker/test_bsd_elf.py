#!/usr/bin/env python3
"""Self-contained FreeBSD/NetBSD/OpenBSD/DragonFly ELF executables and libraries."""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")

PROFILES = {
    "freebsd": (9, "/libexec/ld-elf.so.1", "libc.so.7"),
    "netbsd": (2, "/usr/libexec/ld.elf_so", "libc.so.12"),
    "openbsd": (12, "/usr/libexec/ld.so", "libc.so.102.0"),
    "dragonfly": (0, "/libexec/ld-elf.so.2", "libc.so.8"),
}
MACHINES = {"aarch64": 183, "x86_64": 62}


def elf_info(data, loads):
    def off(addr):
        for flags, poff, vaddr, filesz, _ in loads:
            if vaddr <= addr < vaddr + filesz:
                return poff + (addr - vaddr)
        raise AssertionError(hex(addr))
    dyn = {}
    doff, dsz = None, None
    interp = None
    phoff = struct.unpack_from("<Q", data, 32)[0]
    phentsize, phnum = struct.unpack_from("<HH", data, 54)
    for i in range(phnum):
        p_type, p_flags, p_offset, p_vaddr, _, p_filesz, _, _ = \
            struct.unpack_from("<IIQQQQQQ", data, phoff + i * phentsize)
        if p_type == 1:
            loads.append((p_flags, p_offset, p_vaddr, p_filesz, _))
        elif p_type == 3:
            interp = data[p_offset:p_offset + p_filesz].rstrip(b"\0").decode()
        elif p_type == 2:
            doff, dsz = p_offset, p_filesz
    if doff is not None:
        for i in range(0, dsz, 16):
            tag, val = struct.unpack_from("<qQ", data, doff + i)
            if tag == 0:
                break
            dyn[tag] = val
    return interp, dyn, off


def main():
    if not os.path.exists(CF):
        print("[SKIP] cfabric not built")
        return 0
    source = ("#include <stdio.h>\nint g = 4;\nint add(int a, int b) {\n    return a + b + g;\n}\n")
    main_src = ("#include <stdio.h>\nint main(int argc, char **argv) {\n"
                "    printf(\"%d\\n\", argc);\n    return 0;\n}\n")
    with tempfile.TemporaryDirectory() as td:
        exe_src = os.path.join(td, "main.c")
        lib_src = os.path.join(td, "lib.c")
        with open(exe_src, "w") as f:
            f.write(main_src)
        with open(lib_src, "w") as f:
            f.write(source)
        env = dict(os.environ, PATH="/nonexistent")
        for arch, machine in MACHINES.items():
            for osname, (osabi, interp, libc) in PROFILES.items():
                target = f"{arch}-{osname}"
                exe = os.path.join(td, target + ".exe")
                r = subprocess.run([CF, "--target=" + target, "--exe", "-o", exe, exe_src],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, (target, r.stderr)
                b = open(exe, "rb").read()
                assert b[:4] == b"\x7fELF" and b[4] == 2 and b[5] == 1
                assert b[7] == osabi, (target, b[7], osabi)
                assert struct.unpack_from("<H", b, 16)[0] == 2
                assert struct.unpack_from("<H", b, 18)[0] == machine
                loads = []
                got_interp, dyn, off = elf_info(b, loads)
                assert got_interp == interp, (target, got_interp, interp)
                assert 1 in dyn and 14 not in dyn, (target, dyn)
                # DT_NEEDED is libc
                needed_off = None
                # Locate dynstr via the first load mapping.
                strtab = off(dyn[5])
                needed_off = dyn[1]
                end = b.index(b"\0", strtab + needed_off)
                needed = b[strtab + needed_off:end].decode()
                assert needed == libc, (target, needed, libc)
                # Dynamic undefined imports: exit (not __libc_start_main).
                syms = []
                # Re-read full dynamic section for DT_STRTAB.
                phoff = struct.unpack_from("<Q", b, 32)[0]
                phentsize, phnum = struct.unpack_from("<HH", b, 54)
                dyn_off = dyn_sz = None
                for i in range(phnum):
                    p_type, _, p_offset, _, _, p_filesz, _, _ = \
                        struct.unpack_from("<IIQQQQQQ", b, phoff + i * phentsize)
                    if p_type == 2:
                        dyn_off, dyn_sz = p_offset, p_filesz
                symtab = off(dyn[6])
                nsyms = (dyn_off + dyn_sz - 0)  # count symbols by dynsym size unknown; scan names
                # Find all undefined symbols using hash table nchain if present.
                hash_off = off(dyn[4])
                nchain = struct.unpack_from("<I", b, hash_off + 4)[0]
                for idx in range(1, nchain):
                    st_name = struct.unpack_from("<I", b, symtab + idx * 24)[0]
                    if st_name:
                        end = b.index(b"\0", strtab + st_name)
                        syms.append(b[strtab + st_name:end].decode())
                if arch == "x86_64":
                    startup = {"freebsd": "__libc_start1", "netbsd": "_libc_init",
                               "openbsd": "_csu_finish", "dragonfly": "_init_tls"}[osname]
                    assert startup in syms and "__libc_start_main" not in syms, (target, syms)
                elif osname in ("freebsd", "netbsd", "openbsd"):
                    startup = {"freebsd": "__libc_start1", "netbsd": "_libc_init",
                               "openbsd": "_csu_finish"}[osname]
                    assert startup in syms and "__libc_start_main" not in syms, (target, syms)
                else:
                    assert "exit" in syms and "__libc_start_main" not in syms, (target, syms)

                # Shared library
                lib = os.path.join(td, target + ".so")
                r = subprocess.run([CF, "--target=" + target, "-shared", "-o", lib, lib_src],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, (target, r.stderr)
                lb = open(lib, "rb").read()
                assert lb[7] == osabi
                assert struct.unpack_from("<H", lb, 16)[0] == 3
                lloads = []
                lint, ldyn, loff = elf_info(lb, lloads)
                assert lint is None, target
                lstr = loff(ldyn[5])
                name = lb[lstr + ldyn[1]:lb.index(b"\0", lstr + ldyn[1])].decode()
                assert name == libc
                assert 14 in ldyn

                # DWARF works on BSD images too.
                dwarf = shutil.which("llvm-dwarfdump") or shutil.which("dwarfdump")
                if dwarf:
                    dbg = os.path.join(td, target + ".dbg")
                    dbg_exe = os.path.join(td, target + ".gexe")
                    r = subprocess.run([CF, "--target=" + target, "--exe", "-g", "-o",
                                        dbg_exe, exe_src], env=env, capture_output=True, text=True)
                    assert r.returncode == 0, (target, r.stderr)
                    r = subprocess.run([dwarf, "--verify", dbg_exe], capture_output=True, text=True)
                    assert r.returncode == 0, (target, r.stderr)
                    r = subprocess.run([dwarf, "--debug-line", dbg_exe], capture_output=True, text=True)
                    assert r.returncode == 0 and "main.c" in r.stdout, (target, r.stdout)
    print("[PASS] self-contained BSD ELF executables and shared libraries")
    return 0


if __name__ == "__main__":
    sys.exit(main())
