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


def check_bsd_tls(td, target, arch, osname, env):
    src = os.path.join(td, target + "_tls.c")
    with open(src, "w") as f:
        f.write("""_Thread_local int tls_init = 6;
static _Thread_local int tls_zero;
extern _Thread_local int tls_ext;
int step(void) { tls_zero++; return ++tls_init; }
int use_ext(void) { return ++tls_ext; }
int main(void) { return step() == 7 ? 0 : 1; }
""")
    machine = {"x86_64": 62, "aarch64": 183, "riscv64": 243}[arch]
    tlsrel = {"x86_64": 18, "aarch64": 1030, "riscv64": 11}[arch]
    if arch == "aarch64" and osname == "netbsd":
        # NetBSD's AArch64 elf_machdep.h numbers DTPMOD64/DTPREL64 swapped
        # relative to the Arm ELF ABI used by Linux and the other BSDs.
        gdrel = (1029, 1028)
    else:
        gdrel = {"x86_64": (16, 17), "aarch64": (1028, 1029), "riscv64": (7, 9)}[arch]
    openbsd = osname == "openbsd"
    def parse_image(path, expect_dynamic_tls, is_exe=False, want_gd=False):
        b = open(path, "rb").read()
        assert b[:5] == b"\x7fELF\x02" and struct.unpack_from("<H", b, 18)[0] == machine
        phoff = struct.unpack_from("<Q", b, 32)[0]
        phentsize, phnum = struct.unpack_from("<HH", b, 54)
        loads, tls, dynamic, phs = [], None, None, []
        for i in range(phnum):
            p_type, p_flags, p_offset, p_vaddr, _, p_filesz, p_memsz, p_align = \
                struct.unpack_from("<IIQQQQQQ", b, phoff + i * phentsize)
            phs.append((p_type, p_offset, p_filesz))
            if p_type == 1:
                loads.append((p_flags, p_offset, p_vaddr, p_filesz, p_memsz))
            elif p_type == 2:
                dynamic = (p_offset, p_filesz)
            elif p_type == 7:
                tls = (p_offset, p_vaddr, p_filesz, p_memsz, p_align)
        assert tls is not None, (target, "missing PT_TLS")
        toff, tva, tfsz, tmsz, talign = tls
        assert tfsz == 4 and tmsz >= 8 and talign >= 4, (target, tls)
        assert any(v <= tva and tva + tfsz <= v + fsz for _, _, v, fsz, _ in loads)
        assert any(v <= tva and tva + tmsz <= v + ms for _, _, v, _, ms in loads)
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
        symtab = v2o(dyn[6]); strtab = v2o(dyn[5])
        syms = {}
        for idx in range(1, nchain):
            st_name, st_info, _, st_shndx, st_value, st_size = \
                struct.unpack_from("<IBBHQQ", b, symtab + idx * 24)
            end = b.index(b"\0", strtab + st_name)
            syms[b[strtab + st_name:end].decode()] = (st_info & 0xf, st_shndx, st_value, st_size)
        assert syms.get("tls_init", (0,))[0] == 6 and syms["tls_init"][1] != 0, syms
        assert syms.get("tls_ext", (0,))[0] == 6, syms
        assert (syms["tls_ext"][1] != 0) == (openbsd and is_exe), syms
        if is_exe and arch == "riscv64" and osname in ("freebsd", "netbsd", "openbsd"):
            assert "__libc_start_main" not in syms, syms
            if osname == "freebsd":
                assert syms.get("__libc_start1", (0, 1))[1] == 0, syms
                assert syms.get("environ", (0, 0))[1] != 0, syms
                assert syms.get("__progname", (0, 0))[1] != 0, syms
            elif osname == "netbsd":
                for nm in ("_libc_init", "atexit", "exit"):
                    assert syms.get(nm, (0, 1))[1] == 0, (nm, syms)
                for nm in ("environ", "__progname", "__ps_strings"):
                    assert syms.get(nm, (0, 0))[1] != 0, (nm, syms)
            elif osname == "openbsd":
                for nm in ("_csu_finish", "exit"):
                    assert syms.get(nm, (0, 1))[1] == 0, (nm, syms)
                phdr = [p for p in phs if p[0] == 6]
                note = [p for p in phs if p[0] == 4]
                assert phdr and phdr[0][1] == 64 and phdr[0][2] == phnum * 56, phs
                assert note, phs
                noff, nsz = note[0][1], note[0][2]
                assert nsz == 24, note
                assert struct.unpack_from("<III", b, noff) == (8, 4, 1), b[noff:noff + 12]
                assert b[noff + 12:noff + 20] == b"OpenBSD\0", b[noff + 12:noff + 20]
        rela = v2o(dyn[7]); relasz = dyn[8]
        count = 0
        gdcount = {gdrel[0]: 0, gdrel[1]: 0}
        gdat = {}
        for i in range(0, relasz, 24):
            r_offset, r_info, _ = struct.unpack_from("<QQq", b, rela + i)
            rtype = r_info & 0xffffffff
            if rtype == tlsrel:
                v2o(r_offset)
                count += 1
            if rtype in gdcount:
                v2o(r_offset)
                gdcount[rtype] += 1
                gdat[r_offset] = rtype
        if want_gd:
            assert count == 0, (target, count)
            assert all(n >= 2 for n in gdcount.values()), (target, gdcount)
            pairs = sum(1 for off, t in gdat.items()
                        if t == gdrel[0] and gdat.get(off + 8) == gdrel[1])
            assert pairs >= 2, (target, pairs)
        elif expect_dynamic_tls:
            assert count >= 2, (target, count)
        else:
            # OpenBSD ld.so rejects/discards dynamic TLS relocations; its
            # executables carry statically resolved TP-relative offsets.
            assert count == 0, (target, count)
        return b
    exe_src, definitions = src, []
    if openbsd:
        # Executables can resolve a definition from another input, but
        # OpenBSD's loader cannot supply dynamic TLS imports.
        dep = os.path.join(td, target + "_tls_dep.c")
        with open(dep, "w") as f:
            f.write("_Thread_local int tls_ext;\n")
        definitions = [dep]
        exe_src = os.path.join(td, target + "_tls_exe.c")
        with open(exe_src, "w") as f, open(src) as template:
            f.write(template.read().replace("extern _Thread_local", "_Thread_local"))
        for flag in ("--exe", "--link"):
            r = subprocess.run([CF, "--target=" + target, flag, "-o", exe_src + ".out", src],
                               env=env, capture_output=True, text=True)
            assert r.returncode != 0 and "cannot import TLS symbol 'tls_ext'" in r.stderr, r
    for suffix, args in (("exe", ["--exe"]), ("so", ["-shared"])):
        out = os.path.join(td, target + "_tls." + suffix)
        inp = exe_src if suffix == "exe" else src
        r = subprocess.run([CF, "--target=" + target, *args, "-o", out, inp],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, (target, suffix, r.stderr)
        dynamic_shared = suffix == "so" and not openbsd
        b = parse_image(out, suffix == "so" or not openbsd, is_exe=(suffix == "exe"),
                        want_gd=dynamic_shared)
        if suffix == "so":
            loads = []
            _, dyn, off = elf_info(b, loads)
            if dynamic_shared:
                # General-dynamic TLS is dlopen-safe and must not claim
                # DF_STATIC_TLS.
                assert not dyn.get(30, 0) & 0x10, (target, dyn)
            else:
                # OpenBSD shared TLS remains initial-exec.
                assert dyn.get(30, 0) & 0x10, (target, dyn)
    obj = os.path.join(td, target + "_tls.o")
    r = subprocess.run([CF, "--target=" + target, "-c", "-o", obj, src],
                       env=env, capture_output=True, text=True)
    assert r.returncode == 0, (target, "tls object", r.stderr)
    ob = open(obj, "rb").read()
    assert ob[:4] == b"\x7fELF" and b".tdata\0" in ob and b".tbss\0" in ob, target
    linked = os.path.join(td, target + "_tls_linked")
    r = subprocess.run([CF, "--target=" + target, "--link", "-o", linked, obj, *definitions],
                       env=env, capture_output=True, text=True)
    assert r.returncode == 0, (target, "tls object link", r.stderr)
    parse_image(linked, not openbsd, is_exe=True)
    # -fPIC objects use general-dynamic TLS on non-OpenBSD targets and link
    # into both executables and shared libraries.
    pic_obj = os.path.join(td, target + "_tls_pic.o")
    r = subprocess.run([CF, "--target=" + target, "-fPIC", "-c", "-o", pic_obj, src],
                       env=env, capture_output=True, text=True)
    assert r.returncode == 0, (target, "tls PIC object", r.stderr)
    pic_linked = os.path.join(td, target + "_tls_pic_linked")
    r = subprocess.run([CF, "--target=" + target, "--link", "-o", pic_linked, pic_obj, *definitions],
                       env=env, capture_output=True, text=True)
    assert r.returncode == 0, (target, "tls PIC object link", r.stderr)
    parse_image(pic_linked, (not openbsd), is_exe=True, want_gd=(not openbsd))
    pic_so = os.path.join(td, target + "_tls_pic_so")
    r = subprocess.run([CF, "--target=" + target, "--link", "-shared", "-o", pic_so, pic_obj],
                       env=env, capture_output=True, text=True)
    assert r.returncode == 0, (target, "tls PIC shared link", r.stderr)
    parse_image(pic_so, True, want_gd=(not openbsd))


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

                check_bsd_tls(td, target, arch, osname, env)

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
        # RV64 BSD images carry the same TLS metadata/relocations; there is no
        # RV64 BSD VM profile in this suite.
        for osname in PROFILES:
            check_bsd_tls(td, f"riscv64-{osname}", "riscv64", osname, env)
    print("[PASS] self-contained BSD ELF executables and shared libraries")
    return 0


if __name__ == "__main__":
    sys.exit(main())
