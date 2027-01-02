#!/usr/bin/env python3
"""cfpkg tests: CLI, manifest/build/run, deps/tests/targets, workspaces/cache, cargo import."""
import hashlib
import io
import json
import os
import platform
import re
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
import traceback
from pathlib import Path

os.environ.setdefault("CFPKG_OFFLINE", "1")

ROOT = Path(__file__).resolve().parents[2]
BIN_DIR = Path(os.environ.get("CFPKG_TEST_BIN_DIR", ROOT)).resolve()
CFPKG = BIN_DIR / "cfpkg"
CFABRIC = BIN_DIR / "cfabric"
SELFTEST = ROOT / ("target/tests" if BIN_DIR != ROOT else "build") / "cfpkg_selftest"


def run(args, cwd=None, env=None):
    return subprocess.run(
        [str(CFPKG), *args], capture_output=True, text=True, cwd=cwd or ROOT,
        env=env,
    )


def write_project(path, manifest, source="fn main() -> i32 {\n    println!(\"ok\");\n    0\n}\n"):
    path.mkdir(parents=True, exist_ok=True)
    (path / "cfabric.toml").write_text(manifest)
    (path / "src").mkdir(exist_ok=True)
    if source is not None:
        (path / "src" / "main.rs").write_text(source)


def simple_manifest(name="demo", extra=""):
    return (
        "[package]\n"
        f'name = "{name}"\n'
        'version = "0.1.0"\n'
        'language = "rust"\n'
        'kind = "bin"\n'
        + extra
    )


def copy_example(name, dest, ignore_generated_manifests=False):
    patterns = ["target", "cfpkg.lock"]
    if ignore_generated_manifests:
        patterns.extend(["cfpkg.toml", "cfabric.toml"])
    shutil.copytree(
        ROOT / "examples" / name,
        dest,
        ignore=shutil.ignore_patterns(*patterns),
    )


def test_cfperl_modules():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_project(root, '[package]\nname = "demo"\nversion = "0.1.0"\nlanguage = "cfperl"\n'
                      '[profile.dev]\nflags = ["-Ivendor/lib"]\n', None)
        (root / "src/main.pl").write_text('use Example; print Example::value();')
        lib = root / "vendor/lib"
        lib.mkdir(parents=True)
        for value in ("one", "two"):
            (lib / "Example.pm").write_text(
                f'package Example; use strict; use warnings; sub value {{ "{value}" }} 1;')
            result = run(["run"], cwd=root)
            assert result.returncode == 0 and result.stdout == value, result


def test_version():
    for flag in ("--version", "-V", "version"):
        res = run([flag])
        assert res.returncode == 0, f"{flag} failed: {res.stderr!r}"
        out = res.stdout.strip()
        assert re.fullmatch(r"cfpkg \d+\.\d+\.\d+", out), f"{flag} -> {out!r}"
        assert res.stderr == "", f"{flag} wrote stderr: {res.stderr!r}"


def test_help():
    for flag in ("--help", "-h", "help"):
        res = run([flag])
        assert res.returncode == 0, f"{flag} failed: {res.stderr!r}"
        assert res.stdout.startswith("Usage: cfpkg <command> [options]"), res.stdout
        assert "--version" in res.stdout
        assert "help" in res.stdout
        assert "build" in res.stdout
        assert "run" in res.stdout
        assert res.stderr == ""


def test_import_v():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        mod = root / "v.mod"
        mod.write_text("Module {\n name: 'v2048', // example\n version: '1.2.3'\n"
                       " dependencies: [\n 'user.lib', 'other',\n ]\n}\n")
        (root / "2048.v").write_text("module main\nfn main() { println(42) }\n")
        dest = root / "cfpkg.toml"
        res = run(["import", "v", "--print", str(mod)])
        assert res.returncode == 0 and not dest.exists(), res
        assert 'name = "v2048"' in res.stdout and 'version = "1.2.3"' in res.stdout
        assert 'path = "2048.v"' in res.stdout and 'language = "v"' in res.stdout
        assert '# "user.lib"' in res.stdout and "dependencies" in res.stderr
        assert run(["import", "v", tmp]).returncode == 0
        assert dest.read_text() == res.stdout
        assert run(["import", "v"], root).returncode == 1
        res = run(["run"], root)
        assert res.returncode == 0 and res.stdout.strip() == "42", res
        (root / "other.v").write_text("module other\npub fn answer() int { return 42 }\n")
        assert run(["import", "v", "--force"], root).returncode == 1
        assert run(["import", "v", "--entry", "other.v", "--force"], root).returncode == 0
        saved = dest.read_text()
        assert 'kind = "lib"' in saved and 'path = "other.v"' in saved
        mod.write_text("Module { name: 'unfinished'")
        assert run(["import", "v", "--force"], root).returncode == 1
        assert dest.read_text() == saved


def test_import_cpan():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        meta = root / "META.json"
        meta.write_text(json.dumps({"name": "Demo-Example", "version": "1.2",
                                    "prereqs": {"runtime": {"requires": {"Foo::Bar": ">= 2", "perl": 5}}}}))
        lib = root / "lib/Demo"
        lib.mkdir(parents=True)
        (lib / "Example.pm").write_text("package Demo::Example; sub value { 42 } 1;")
        dest = root / "cfpkg.toml"
        res = run(["import", "cpan", "--dry-run", str(meta)])
        assert res.returncode == 0 and not dest.exists(), res
        assert 'kind = "lib"' in res.stdout and 'path = "lib/Demo/Example.pm"' in res.stdout
        assert 'version = "1.2.0"' in res.stdout and '# "Foo::Bar" ">= 2"' in res.stdout
        assert '# "perl" "5"' in res.stdout
        (root / "main.pl").write_text("use Demo::Example; print Demo::Example::value();")
        assert run(["import", "cpan", tmp]).returncode == 0
        assert 'language = "cfperl"' in dest.read_text()
        res = run(["run"], root)
        assert res.returncode == 0 and res.stdout == "42", res
        cpan = root / "cpanfile"
        cpan.write_text("# runtime\nrequires 'JSON', '4.0';\nrequires('DBI' => 1.2);\nrequires 'URI';")
        assert run(["import", "cpan", "cpanfile"], root).returncode == 1
        res = run(["import", "cpan", "--force", str(cpan)])
        assert res.returncode == 0, res
        saved = dest.read_text()
        assert '# "JSON" "4.0"' in saved and '# "DBI" "1.2"' in saved and '# "URI"' in saved
        cpan.write_text("system 'touch unexpected';")
        assert run(["import", "cpan", "--force", "cpanfile"], root).returncode == 1
        assert not (root / "unexpected").exists() and dest.read_text() == saved
        meta.write_text("{")
        assert run(["import", "cpan", "--force"], root).returncode == 1
        assert dest.read_text() == saved


def test_import_command():
    usage = run(["import", "--help"]).stdout
    assert run(["import"]).returncode == 2
    res = run(["import", "unknown"])
    assert res.returncode == 2 and "unknown import source 'unknown'" in res.stderr
    for source in ("cargo", "swiftpm", "pyproject", "requirements", "v", "cpan"):
        assert source in usage
        res = run(["import", source, "--help"])
        assert res.returncode == 0 and not res.stderr, res
        assert res.stdout.startswith(f"Usage: cfpkg import {source} ")
        assert run(["help", "import", source]).stdout == res.stdout


def test_help_command():
    for command in ("new", "init", "build", "run", "check", "test", "clean", "tree", "metadata", "add", "remove", "package", "install", "import", "kernel"):
        res = run([command, "--help"])
        assert res.returncode == 0, f"{command} --help failed: {res.stderr!r}"
        assert res.stdout.startswith(f"Usage: cfpkg {command}"), res.stdout
        assert res.stderr == ""
        res = run(["help", command])
        assert res.returncode == 0, f"help {command} failed: {res.stderr!r}"
        assert res.stdout.startswith(f"Usage: cfpkg {command}"), res.stdout
        assert res.stderr == ""
    for command in ("build", "run", "check", "test"):
        alias = command[0]
        expected = run([command, "--help"]).stdout
        assert "-r, --release" in expected
        for args in ([alias, "--help"], ["help", alias]):
            res = run(args)
            assert res.returncode == 0, res.stderr
            assert res.stdout == expected
    res = run(["help", "version"])
    assert res.returncode == 0
    assert res.stdout.strip() == f"cfpkg {re.search(r'cfpkg (\S+)', run(['--version']).stdout).group(1)}"
    res = run(["help", "frobnicate"])
    assert res.returncode == 2
    assert "unknown command 'frobnicate'" in res.stderr
    res = run(["help", "build", "extra"])
    assert res.returncode == 2
    assert "unexpected argument" in res.stderr


def test_kernel_tools():
    import gzip as gzip_mod
    import struct as struct_mod

    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        # linux config Phase 1: .config -> autoconf.h + auto.conf
        src = td / "linux"
        src.mkdir()
        (src / "Makefile").write_text(
            "VERSION = 6\nPATCHLEVEL = 12\nSUBLEVEL = 0\nEXTRAVERSION =\n")
        (src / ".config").write_text(
            "CONFIG_X86_64=y\n"
            "CONFIG_MODULES=m\n"
            'CONFIG_NAME_STR="hello \\"world\\""\n'
            "CONFIG_COUNT=42\n"
            "CONFIG_BASE=0x1000\n"
            "# CONFIG_UNSET_THING is not set\n"
        )
        res = run(["kernel", "linux", "config", str(src)])
        assert res.returncode == 0, res.stderr
        autoconf = (src / "include/generated/autoconf.h").read_text()
        assert "#define CONFIG_X86_64 1" in autoconf
        assert "#define CONFIG_MODULES_MODULE 1" in autoconf
        assert '#define CONFIG_NAME_STR "hello \\"world\\""' in autoconf
        assert "#define CONFIG_COUNT 42" in autoconf
        assert "#define CONFIG_BASE 0x1000" in autoconf
        assert "UNSET_THING" not in autoconf
        auto_conf = (src / "include/config/auto.conf").read_text()
        assert "CONFIG_X86_64=y" in auto_conf
        assert "CONFIG_MODULES=m" in auto_conf
        assert 'CONFIG_NAME_STR=hello "world"' in auto_conf
        assert "UNSET_THING" not in auto_conf

        # ar / gzip / objcopy-binary / mkpiggy on a tiny cc-built program
        cc = shutil.which("cc")
        assert cc, "cc required for kernel tool test"
        (td / "prog.c").write_text(
            "int helper(void) { return 40; }\n"
            "int main(void) { return helper() + 2; }\n")
        obj = td / "prog.o"
        assert subprocess.run([cc, "-c", str(td / "prog.c"), "-o", str(obj)]).returncode == 0
        long_obj = td / "a_very_long_object_name.o"
        shutil.copy(obj, long_obj)
        archive = td / "test.a"
        res = run(["kernel", "tool", "ar", str(archive), str(obj), str(long_obj)])
        assert res.returncode == 0, res.stderr
        raw = archive.read_bytes()
        assert raw[:8] == b"!<arch>\n"
        assert b"a_very_long_object_name.o" in raw  # string table
        assert b"helper" in raw  # symbol index
        assert b"prog.o/" in raw

        data = (td / "prog.c").read_bytes() * 5000 + bytes(range(256)) * 10
        (td / "blob.bin").write_bytes(data)
        res = run(["kernel", "tool", "gzip", str(td / "blob.bin"), str(td / "blob.gz")])
        assert res.returncode == 0, res.stderr
        assert gzip_mod.decompress((td / "blob.gz").read_bytes()) == data

        if sys.platform.startswith("linux"):
            prog = td / "prog"
            assert subprocess.run(
                [cc, "-nostdlib", "-Wl,-e,main", "-o", str(prog), str(obj)]).returncode == 0
            res = run(["kernel", "tool", "objcopy-binary", str(prog), str(td / "prog.bin")])
            assert res.returncode == 0, res.stderr
            elf = prog.read_bytes()
            e_phoff = struct_mod.unpack_from("<Q", elf, 32)[0]
            e_phentsize, e_phnum = struct_mod.unpack_from("<HH", elf, 54)
            spans = []
            for i in range(e_phnum):
                off = e_phoff + i * e_phentsize
                (p_type,) = struct_mod.unpack_from("<I", elf, off)
                if p_type != 1:
                    continue
                p_offset, _p_vaddr, p_paddr, p_filesz = struct_mod.unpack_from(
                    "<QQQQ", elf, off + 8)
                if p_filesz:
                    spans.append((p_paddr, p_offset, p_filesz))
            base = min(s[0] for s in spans)
            end = max(s[0] + s[2] for s in spans)
            expect = bytearray(end - base)
            for paddr, off, filesz in spans:
                expect[paddr - base:paddr - base + filesz] = elf[off:off + filesz]
            assert (td / "prog.bin").read_bytes() == bytes(expect)

        res = run(["kernel", "tool", "mkpiggy", str(td / "blob.gz"), str(td / "piggy.S")])
        assert res.returncode == 0, res.stderr
        piggy = (td / "piggy.S").read_text()
        assert f"z_input_len = {(td / 'blob.gz').stat().st_size}" in piggy
        assert f"z_output_len = {len(data)}" in piggy
        assert '.incbin "' in piggy

        # --- internal tools replacing GNU awk/objcopy/ld/gcc -E/-S ---
        def elf64_sections(blob):
            (e_shoff,) = struct_mod.unpack_from("<Q", blob, 40)
            e_shentsize, e_shnum, e_shstrndx = struct_mod.unpack_from("<HHH", blob, 58)
            hdrs = []
            for i in range(e_shnum):
                off = e_shoff + i * e_shentsize
                nm, tp = struct_mod.unpack_from("<II", blob, off)
                (sh_off, sh_size) = struct_mod.unpack_from("<QQ", blob, off + 24)
                hdrs.append((nm, tp, sh_off, sh_size))
            _nm, _tp, str_off, str_size = hdrs[e_shstrndx]
            out = []
            for nm, tp, _off, _sz in hdrs:
                end = blob.find(b"\0", str_off + nm, str_off + str_size)
                out.append((blob[str_off + nm:end].decode(), tp))
            return out

        if sys.platform.startswith("linux"):
            # objcopy-strip: -S -R .comment keeps PT_LOAD bytes identical
            prog_dbg = td / "prog_dbg"
            assert subprocess.run(
                [cc, "-g", "-nostdlib", "-Wl,-e,main", "-o", str(prog_dbg), str(obj)]).returncode == 0
            stripped = td / "prog.stripped"
            res = run(["kernel", "tool", "objcopy-strip", str(prog_dbg), str(stripped),
                       "-S", "-R", ".comment"])
            assert res.returncode == 0, res.stderr
            secs = elf64_sections(stripped.read_bytes())
            assert all(tp != 2 for _nm, tp in secs), secs  # no SHT_SYMTAB
            assert all(nm != ".comment" for nm, tp in secs if tp != 0)
            assert all(not nm.startswith(".debug") for nm, tp in secs if tp != 0)
            res = run(["kernel", "tool", "objcopy-binary", str(prog_dbg), str(td / "a.bin")])
            assert res.returncode == 0, res.stderr
            res = run(["kernel", "tool", "objcopy-binary", str(stripped), str(td / "b.bin")])
            assert res.returncode == 0, res.stderr
            assert (td / "a.bin").read_bytes() == (td / "b.bin").read_bytes()

            # ld-r: partial-link two objects and run the result
            (td / "a.c").write_text(
                "extern int ext_fn(void);\nstatic int local_a = 5;\n"
                "int fn_a(void){ return local_a + ext_fn(); }\n")
            (td / "b.c").write_text(
                "extern int fn_a(void);\nint data_b = 4;\n"
                "int ext_fn(void){ return 40; }\n"
                "int fn_b(void){ return fn_a() + data_b; }\n")
            for nm in ("a", "b"):
                assert subprocess.run(
                    [cc, "-c", str(td / f"{nm}.c"), "-o", str(td / f"{nm}.o")]).returncode == 0
            res = run(["kernel", "tool", "ld-r", str(td / "merged.o"),
                       str(td / "a.o"), str(td / "b.o")])
            assert res.returncode == 0, res.stderr
            (td / "m.c").write_text(
                "int fn_b(void); int main(void){ return fn_b() == 49 ? 0 : 1; }\n")
            assert subprocess.run(
                [cc, str(td / "m.c"), str(td / "merged.o"), "-o", str(td / "merged_prog")]).returncode == 0
            assert subprocess.run([str(td / "merged_prog")]).returncode == 0

        # inat-tables: internal awk replacement on a minimal opcode map
        inat_src = td / "inatlinux"
        (inat_src / "arch/x86/lib").mkdir(parents=True)
        (inat_src / "arch/x86/lib/x86-opcode-map.txt").write_text(
            "Table: Primary\n"
            "Referrer:\n"
            "AVXcode:\n"
            "00: ADD Eb,Gb\n"
            "63: MOVSXD Gv,Ed (v1)\n"
            "f6: Grp3_1 Eb (1A)\n"
            "0f: escape # 0F\n"
            "EndTable\n"
            "\n"
            "Table: Escape 0x0F\n"
            "Referrer: 0F\n"
            "1f: NOP Ev\n"
            "EndTable\n"
            "\n"
            "GrpTable: Grp3_1\n"
            "0: TEST Eb,Ib\n"
            "2: NOT Eb\n"
            "EndTable\n")
        res = run(["kernel", "tool", "inat-tables", str(inat_src)])
        assert res.returncode == 0, res.stderr
        inat_out = (inat_src / "arch/x86/lib/inat-tables.c").read_text()
        assert "inat_primary_table[INAT_OPCODE_TABLE_SIZE]" in inat_out
        assert "[0x00] = INAT_MODRM," in inat_out
        assert "[0x63] = INAT_MODRM | INAT_VEXOK," in inat_out
        assert "INAT_MAKE_ESCAPE(1)" in inat_out
        assert "inat_escape_table_1[INAT_OPCODE_TABLE_SIZE]" in inat_out
        assert "inat_group_table_1[INAT_GROUP_TABLE_SIZE]" in inat_out
        assert "INAT_MAKE_GROUP(1)" in inat_out

        # crc32table: internal hostprog replacement (slice-by-8 tables)
        crc_src = td / "crclinux"
        (crc_src / "include/generated").mkdir(parents=True)
        (crc_src / "include/linux").mkdir(parents=True)
        (crc_src / "include/generated/autoconf.h").write_text("#define CONFIG_64BIT 1\n")
        (crc_src / "include/linux/crc32poly.h").write_text(
            "#define CRC32_POLY_LE 0xedb88320\n"
            "#define CRC32_POLY_BE 0x04c11db7\n"
            "#define CRC32C_POLY_LE 0x82F63B78\n")
        res = run(["kernel", "tool", "crc32table", str(crc_src)])
        assert res.returncode == 0, res.stderr
        crc_out = (crc_src / "lib/crc32table.h").read_text()
        assert "crc32table_le[8][256]" in crc_out
        assert "tole(0x77073096L)" in crc_out  # CRC32 byte table[1]
        assert "tole(0xf26b8303L)" in crc_out  # CRC32C byte table[1]
        assert "crc32table_be[8][256]" in crc_out

        # offsets-probe: bounds.h values via a cfabric-compiled probe object
        probe_src = td / "probelinux"
        (probe_src / "include/linux").mkdir(parents=True)
        (probe_src / "include/generated").mkdir(parents=True)
        (probe_src / "kernel").mkdir(parents=True)
        (probe_src / "include/linux/compiler-version.h").write_text("")
        (probe_src / "include/linux/compiler_types.h").write_text("")
        (probe_src / "include/generated/autoconf.h").write_text("#define CONFIG_SMP 1\n")
        (probe_src / "include/linux/kconfig.h").write_text(
            "#include <generated/autoconf.h>\n")
        (probe_src / "include/linux/probe-test.h").write_text(
            "#ifndef _LINUX_PROBE_TEST_H\n#define _LINUX_PROBE_TEST_H\n"
            "#define offsetof(TYPE, MEMBER) __builtin_offsetof(TYPE, MEMBER)\n"
            "struct mystruct { char a; long b; int c; };\n#endif\n")
        (probe_src / "kernel/bounds.c").write_text(
            "#define __GENERATING_BOUNDS_H\n"
            "#include <linux/probe-test.h>\n"
            "int main(void)\n{\n"
            "\tDEFINE(NR_THINGS, 42);\n"
            "#ifdef CONFIG_SMP\n"
            "\tDEFINE(NR_CPUS_BITS, 7);\n"
            "#endif\n"
            "\tBLANK();\n"
            "\tCOMMENT(hello world)\n"
            "\tOFFSET(FIELD_B, mystruct, b);\n"
            "\treturn 0;\n}\n")
        res = run(["kernel", "tool", "offsets-probe", str(probe_src), "kernel/bounds.c",
                   "__LINUX_BOUNDS_H__", "include/generated/bounds.h"])
        assert res.returncode == 0, res.stderr
        bounds_out = (probe_src / "include/generated/bounds.h").read_text()
        assert "#define NR_THINGS 42 /* 42 */" in bounds_out
        assert "#define NR_CPUS_BITS 7 /* 7 */" in bounds_out
        assert "#define FIELD_B 8 /* offsetof(struct mystruct, b) */" in bounds_out
        assert "/* hello world */" in bounds_out

        # relocs: internal hostprog replacement (64-bit absolute relocs)
        if sys.platform.startswith("linux"):
            (td / "r.c").write_text(
                "int arr[4]={1,2,3,4};\nint *p=&arr[2];\n"
                "int f(void){return arr[1];}\nint (*fp)(void)=f;\n"
                "char *s=\"hi\";\n"
                "void _start(void){ for(;;) __asm__ volatile(\"hlt\"); }\n")
            assert subprocess.run(
                [cc, "-nostdlib", "-no-pie", "-Wl,-e,_start", "-Wl,--emit-relocs",
                 "-o", str(td / "rprog"), str(td / "r.c")]).returncode == 0
            res = run(["kernel", "tool", "relocs", str(td / "rprog"), str(td / "r.relocs")])
            assert res.returncode == 0, res.stderr
            rel_blob = (td / "r.relocs").read_bytes()
            assert len(rel_blob) >= 12 and len(rel_blob) % 4 == 0
            assert struct_mod.unpack_from("<I", rel_blob, 0)[0] == 0  # stop word
            entries = struct_mod.unpack_from("<%dI" % (len(rel_blob) // 4),
                                             rel_blob, 0)
            assert any(v != 0 for v in entries)  # real absolute relocs present
            # --realmode is invalid on a 64-bit ELF
            res = run(["kernel", "tool", "relocs", "--realmode",
                       str(td / "rprog"), str(td / "r2.relocs")])
            assert res.returncode != 0

        # cfabric -E: assembly preprocessing defines __ASSEMBLER__
        (td / "x.lds.S").write_text(
            "#ifndef __ASSEMBLER__\nC_ONLY_BRANCH\n#endif\n"
            "SECTIONS { .text 0x1000 : { *(.text) } }\n")
        pp_out = td / "x.lds"
        res = subprocess.run(
            [str(CFABRIC), "--preprocess-only", "-P", "-D__ASSEMBLY__",
             "-o", str(pp_out), str(td / "x.lds.S")],
            capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        pp_text = pp_out.read_text()
        assert "SECTIONS" in pp_text
        assert "C_ONLY_BRANCH" not in pp_text


def _elf_rela_types(path):
    """All relocation types (low 32 bits of r_info) in an ELF object."""
    import struct as _s
    data = Path(path).read_bytes()
    assert data[:4] == b"\x7fELF" and data[4] == 2 and data[5] == 1  # 64-bit LE
    e_shoff, = _s.unpack_from("<Q", data, 0x28)
    e_shentsize, e_shnum, _ = _s.unpack_from("<HHH", data, 0x3A)
    types = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        # sh_name(I) sh_type(I) sh_flags(Q) sh_addr(Q) sh_offset(Q) sh_size(Q)
        sh_type, = _s.unpack_from("<I", data, off + 4)
        sh_offset, sh_size = _s.unpack_from("<QQ", data, off + 24)
        if sh_type != 4:  # SHT_RELA
            continue
        for j in range(sh_size // 24):
            r_info, = _s.unpack_from("<Q", data, sh_offset + j * 24 + 8)
            types.append(r_info & 0xFFFFFFFF)
    return types


def test_asm_suffix_prefix_audit():
    # Byte-exact encodings vs GAS for the suffix/prefix classes found by
    # the assembler audit (see src/frontend/assembly.c encoder):
    # unsuffixed destination-based size inference, byte-immediate forms,
    # shift-by-%cl opcodes, shld/shrd CL forms, accumulator forms,
    # crc32 source sizing, in/out widths, push/pop and iret defaults,
    # and rejection of high-byte/REX conflicts and r8+ in 32-bit mode.
    cases = [
        ("\tcmpb $0xff, %al\n", "3c ff", "x64"),
        ("\taddb $1, (%rax)\n", "80 00 01", "x64"),
        ("\tcmpb $1, %bl\n", "80 fb 01", "x64"),
        ("\ttestw $1, %ax\n", "66 a9 01 00", "x64"),
        ("\ttestl $1, %ebx\n", "f7 c3 01 00 00 00", "x64"),
        ("\tcmpl $0x12345678, %eax\n", "3d 78 56 34 12", "x64"),
        ("\tshl %cl, %rax\n", "48 d3 e0", "x64"),
        ("\tshl %cl, %eax\n", "d3 e0", "x64"),
        ("\tshlb %cl, %al\n", "d2 e0", "x64"),
        ("\tshld %cl, %eax, %ebx\n", "0f a5 c3", "x64"),
        ("\tshrd %cl, %eax, %ebx\n", "0f ad c3", "x64"),
        ("\tmul %eax\n", "f7 e0", "x64"),
        ("\tmul %al\n", "f6 e0", "x64"),
        ("\tcmovnb %eax, %ebx\n", "0f 43 d8", "x64"),
        ("\tcmovnl %eax, %ebx\n", "0f 4d d8", "x64"),
        ("\tcmovoq %rax, %rbx\n", "48 0f 40 d8", "x64"),
        ("\tcrc32 %al, %eax\n", "f2 0f 38 f0 c0", "x64"),
        ("\tcrc32 %ax, %eax\n", "66 f2 0f 38 f1 c0", "x64"),
        ("\tcrc32 %rax, %rax\n", "f2 48 0f 38 f1 c0", "x64"),
        ("\tinw $0x80, %ax\n", "66 e5 80", "x64"),
        ("\tinl $0x80, %eax\n", "e5 80", "x64"),
        ("\tinb $0x80, %al\n", "e4 80", "x64"),
        ("\tpush %rax\n", "50", "x64"),
        ("\tpush %r8\n", "41 50", "x64"),
        ("\tpop %rax\n", "58", "x64"),
        ("\tiret\n", "cf", "x64"),
        ("\tiretq\n", "48 cf", "x64"),
        ("\txlatb\n", "d7", "x64"),
        ("\tlahf\n", "9f", "x64"),
        ("\tsahf\n", "9e", "x64"),
        ("\tenter $16, $0\n", "c8 10 00 00", "x64"),
        ("\txchg %eax, %ebx\n", "93", "x64"),
        ("\txchg %rax, %rbx\n", "48 93", "x64"),
        ("\tcmp %dil, %sil\n", "40 38 fe", "x64"),
        ("\tmov %r8b, %al\n", None, "i386"),   # extended regs invalid in 32-bit
        ("\tcmp %ah, %sil\n", None, "x64"),    # high-byte + REX conflict
    ]
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        for idx, (src_text, expect, arch) in enumerate(cases):
            src = td / f"audit{idx}.s"
            obj = td / f"audit{idx}.o"
            src.write_text("\t.text\n" + src_text)
            res = subprocess.run([str(CFABRIC), f"--arch={arch}", "-c", str(src),
                                  "-o", str(obj)], capture_output=True, text=True)
            if expect is None:
                assert res.returncode != 0, (src_text, "expected rejection")
                continue
            assert res.returncode == 0, (src_text, res.stderr)
            secs, _syms = _elf64_sections(obj) if arch == "x64" else ({}, {})
            data = secs.get(".text", b"") if arch == "x64" else obj.read_bytes()
            want = bytes(int(x, 16) for x in expect.split())
            assert want in data, (src_text, expect, data.hex(" "))


def test_repro_date_macros():
    # __DATE__/__TIME__ are deterministic: SOURCE_DATE_EPOCH formatted
    # in UTC when set (invalid values fall back to the epoch).
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / "date.c"
        src.write_text(
            '#include <stdio.h>\n'
            'int main(void){ printf("%s %s\\n", __DATE__, __TIME__); return 0; }\n')
        for env, expect in (({}, "Jan 01 1970 00:00:00"),
                            ({"SOURCE_DATE_EPOCH": "1700000000"}, "Nov 14 2023 22:13:20"),
                            ({"SOURCE_DATE_EPOCH": "bogus"}, "Jan 01 1970 00:00:00")):
            exe = td / "date"
            run_env = dict(os.environ)
            run_env.pop("SOURCE_DATE_EPOCH", None)
            run_env.update(env)
            res = subprocess.run([str(CFABRIC), "--exe", str(src), "-o", str(exe)],
                                 capture_output=True, text=True, env=run_env)
            assert res.returncode == 0, res.stderr
            out = subprocess.run([str(exe)], capture_output=True, text=True)
            assert out.returncode == 0, out.stderr
            assert out.stdout.strip() == expect, (env, out.stdout)


def can_run_x64():
    if platform.machine().lower() in ("x86_64", "amd64"):
        return True
    return (sys.platform == "darwin" and
            subprocess.run(["arch", "-x86_64", "/usr/bin/true"], capture_output=True).returncode == 0)


def test_struct_return_by_value():
    # x86-64 struct returns copy into a caller-provided buffer whose address
    # travels in r10 (the callee saves r10 in its prologue and copies the
    # record there before returning).  Nothing may be read from the callee's
    # dead stack frame after `ret`, which is what used to corrupt returns
    # when an interrupt reused that frame.  Covers the kernel's pfn_pte shape
    # (inline helper returning a compound literal), larger records, struct
    # arguments, nested calls, indirect calls and a cross-TU callee.
    if not can_run_x64():
        return
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        lib = td / "sret_lib.c"
        lib.write_text(
            "struct Big { long a, b, c, d; };\n"
            "struct Big lib_make(long v) {\n"
            "    struct Big g = { v, v + 1, v + 2, v + 3 };\n"
            "    return g;\n"
            "}\n")
        lib_o = td / "sret_lib.o"
        res = subprocess.run([str(CFABRIC), "--arch=x64", "-c", str(lib),
                              "-o", str(lib_o)], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr

        src = td / "sret_main.c"
        src.write_text(
            "#include <stdio.h>\n"
            "typedef struct { unsigned long pte; } pte_t;\n"
            "typedef struct { unsigned long pgprot; } pgprot_t;\n"
            "struct Big { long a, b, c, d; };\n"
            "struct Big lib_make(long v);\n"
            "static inline pte_t native_make_pte(unsigned long x) {\n"
            "    return (pte_t){ .pte = x };\n"
            "}\n"
            "static inline pte_t pfn_pte(unsigned long page_nr, pgprot_t pgprot) {\n"
            "    unsigned long pfn = page_nr << 12;\n"
            "    pfn &= 0xffffffffff000UL;\n"
            "    return native_make_pte(pfn | pgprot.pgprot);\n"
            "}\n"
            "__attribute__((noinline)) pte_t mk_pte(unsigned long a, pgprot_t b) {\n"
            "    return pfn_pte(a, b);\n"
            "}\n"
            "__attribute__((noinline)) pte_t mk_pte_var(unsigned long a, pgprot_t b) {\n"
            "    pte_t p = pfn_pte(a, b);\n"
            "    return p;\n"
            "}\n"
            "__attribute__((noinline)) struct Big grow(struct Big g) {\n"
            "    g.a += 100; g.b += 200; g.c += 300; g.d += 400;\n"
            "    return g;\n"
            "}\n"
            "__attribute__((noinline)) struct Big make_big(long v) {\n"
            "    struct Big g = { v, v * 2, v * 3, v * 4 };\n"
            "    return g;\n"
            "}\n"
            "static struct Big (*big_fp)(long) = make_big;\n"
            "int main(void) {\n"
            "    int bad = 0;\n"
            "    for (long i = 0; i < 20000; i++) {\n"
            "        pgprot_t prot = { 0x8000000000000163UL };\n"
            "        unsigned long want = ((i << 12) & 0xffffffffff000UL) |\n"
            "                             0x8000000000000163UL;\n"
            "        pte_t a = mk_pte((unsigned long)i, prot);\n"
            "        pte_t b = mk_pte_var((unsigned long)i, prot);\n"
            "        if (a.pte != want || b.pte != want) bad++;\n"
            "        struct Big g = grow(make_big(i));\n"
            "        if (g.a != i + 100 || g.b != i * 2 + 200 ||\n"
            "            g.c != i * 3 + 300 || g.d != i * 4 + 400) bad++;\n"
            "        struct Big h = grow(big_fp(i));\n"
            "        if (h.a != i + 100 || h.d != i * 4 + 400) bad++;\n"
            "        struct Big l = lib_make(i);\n"
            "        if (l.a != i || l.b != i + 1 || l.c != i + 2 || l.d != i + 3) bad++;\n"
            "    }\n"
            "    printf(\"bad=%d\\n\", bad);\n"
            "    return bad != 0;\n"
            "}\n")
        exe = td / "sret_main"
        if sys.platform == "darwin" and platform.machine() == "arm64":
            # The native object linker requires the host architecture. Use
            # the cross-target Mach-O multi-TU linker under Apple Silicon.
            args = ["--arch=x64", "--link", str(src), str(lib)]
        else:
            args = ["--arch=x64", "--exe", str(src), str(lib_o)]
        res = subprocess.run([str(CFABRIC), *args, "-o", str(exe)],
                             capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        out = subprocess.run([str(exe)], capture_output=True, text=True)
        assert out.returncode == 0, (out.stdout, out.stderr)
        assert out.stdout.strip() == "bad=0", out.stdout

        # The call expression must also work when the callee is IR-inlined
        # (small static helper returning a struct): the caller uses the
        # callee's returned address rather than an uninitialized temp.
        inl = td / "sret_inl.c"
        inl.write_text(
            "#include <stdio.h>\n"
            "struct P { unsigned long v; };\n"
            "static inline struct P bump(unsigned long x) {\n"
            "    return (struct P){ .v = x + 3 };\n"
            "}\n"
            "__attribute__((noinline)) struct P f(unsigned long x) {\n"
            "    return bump(x);\n"
            "}\n"
            "__attribute__((noinline)) struct P g(unsigned long x) {\n"
            "    struct P p = bump(x);\n"
            "    return p;\n"
            "}\n"
            "int main(void) {\n"
            "    int bad = 0;\n"
            "    for (unsigned long i = 0; i < 20000; i++) {\n"
            "        struct P a = f(i), b = g(i);\n"
            "        if (a.v != i + 3 || b.v != i + 3) bad++;\n"
            "    }\n"
            "    printf(\"bad=%d\\n\", bad);\n"
            "    return bad != 0;\n"
            "}\n")
        exe2 = td / "sret_inl"
        res = subprocess.run([str(CFABRIC), "--arch=x64", "--exe", str(inl),
                              "-o", str(exe2)], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        out = subprocess.run([str(exe2)], capture_output=True, text=True)
        assert out.returncode == 0, (out.stdout, out.stderr)
        assert out.stdout.strip() == "bad=0", out.stdout


def test_asm_metadata_not_in_rodata():
    """Inline asm template/constraint text stays out of the emitted .rodata
    (it lives in the non-emitted metadata pool), while runtime string literals
    and register-asm labels keep working."""
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / "meta.c"
        src.write_text(
            "const char *msg = \"RUNTIME_STR_MARKER\";\n"
            "int f(int x)\n"
            "{\n"
            "    asm volatile(\"addl $5, %0 ; /* ASM_TEMPLATE_MARKER */\" : \"+r\"(x));\n"
            "    return x;\n"
            "}\n"
            "int reg_label(void)\n"
            "{\n"
            "    register int v asm(\"eax\");\n"
            "    v = 7;\n"
            "    asm volatile(\"addl $1, %0\" : \"+r\"(v));\n"
            "    return v;\n"
            "}\n"
            "int main(void) { return (f(37) == 42 && reg_label() == 8 && msg[0] == 'R') ? 0 : 1; }\n")
        obj = td / "meta.o"
        res = subprocess.run([str(CFABRIC), "--arch=x64", "-c", str(src), "-o", str(obj)],
                             capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        data = obj.read_bytes()
        assert b"RUNTIME_STR_MARKER" in data
        assert b"ASM_TEMPLATE_MARKER" not in data
        assert b"addl $5, %0" not in data
        if can_run_x64():
            exe = td / "meta"
            res = subprocess.run([str(CFABRIC), "--arch=x64", "--exe", str(src), "-o", str(exe)],
                                 capture_output=True, text=True)
            assert res.returncode == 0, res.stderr
            assert subprocess.run([str(exe)]).returncode == 0


def test_internal_ld():
    """cfpkg kernel tool ld: linker-script ELF linking (replaces GNU ld)."""
    import struct as _s
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        # --- ELF64 x86-64: two objects, script with PHDRS, symbols, fill,
        # ALIGN, SORT, KEEP, LONG data, /DISCARD/, PROVIDE, ASSERT, build-id.
        (td / "entry.s").write_text(
            "\t.section .text.entry,\"ax\"\n"
            "\t.globl _start\n"
            "_start:\n"
            "\tlea _provided(%rip), %rdi\n"
            "\tlea msg(%rip), %rsi\n"
            "\tcall helper\n"
            "\tmov %eax, %edi\n"
            "\tmov $60, %eax\n"
            "\tsyscall\n"
            "\t.section .rodata,\"a\"\n"
            "\t.globl msg\n"
            "msg:\n"
            "\t.asciz \"cfabric internal ld\"\n")
        (td / "helper.s").write_text(
            "\t.section .text.zz,\"ax\"\n"
            "\t.globl zz_sym\n"
            "zz_sym:\n"
            "\tret\n"
            "\t.section .text.aa,\"ax\"\n"
            "\t.globl aa_sym\n"
            "aa_sym:\n"
            "\tret\n"
            "\t.section .text.helper,\"ax\"\n"
            "\t.globl helper\n"
            "helper:\n"
            "\tmov $42, %eax\n"
            "\tret\n")
        for stem in ("entry", "helper"):
            r = subprocess.run([str(CFABRIC), "--os=linux", "--arch=x64", "-c", str(td / f"{stem}.s"),
                                 "-o", str(td / f"{stem}.o")],
                                capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
        (td / "t.lds").write_text(
            "ENTRY(_start)\n"
            "PHDRS { text PT_LOAD FLAGS(5); }\n"
            "SECTIONS {\n"
            "  . = 0x400000;\n"
            "  .text : {\n"
            "    _text = .;\n"
            "    KEEP(*(.text.entry))\n"
            "    . = ALIGN(64);\n"
            "    *(SORT(.text.*))\n"
            "    _etext = .;\n"
            "  } :text = 0xcccccccc\n"
            "  . = ALIGN(0x1000);\n"
            "  .rodata : {\n"
            "    _rodata = .;\n"
            "    *(.rodata)\n"
            "    LONG(0x12345678)\n"
            "    _erodata = .;\n"
            "  } :text\n"
            "  .notes : { KEEP(*(.note.*)) } :text\n"
            "  /DISCARD/ : { *(.comment) }\n"
            "  PROVIDE(_provided = _text);\n"
            "  _end = ALIGN(ABSOLUTE(.), 0x1000);\n"
            "  . = ASSERT(_end >= 0x401000, \"image too small\");\n"
            "}\n")
        exe = td / "out64"
        r = run(["kernel", "tool", "ld", "-m", "elf_x86_64", "-z", "noexecstack",
                 "-z", "max-page-size=0x1000", "--build-id=sha1",
                 "--orphan-handling=warn", "-T", "t.lds",
                 "entry.o", "helper.o", "-o", "out64"], cwd=td)
        assert r.returncode == 0, r.stderr
        data = exe.read_bytes()
        assert data[:4] == b"\x7fELF" and data[4] == 2
        e_type, = _s.unpack_from("<H", data, 16)
        e_machine, = _s.unpack_from("<H", data, 18)
        e_entry, = _s.unpack_from("<Q", data, 24)
        e_phoff, = _s.unpack_from("<Q", data, 32)
        e_phentsize, e_phnum = _s.unpack_from("<HH", data, 54)
        assert (e_type, e_machine) == (2, 62)   # ET_EXEC, EM_X86_64
        secs, syms = _elf64_sections(exe)
        assert e_entry == syms["_start"] == syms["_text"] == 0x400000
        assert syms["_provided"] == syms["_text"]
        assert syms["aa_sym"] < syms["zz_sym"] < syms["_etext"]
        assert syms["_rodata"] % 0x1000 == 0
        assert syms["_end"] % 0x1000 == 0 and syms["_end"] >= 0x401000
        # code fill pattern and trailing data directive
        assert b"\xcc" * 8 in secs[".text"]
        assert secs[".rodata"].endswith(_s.pack("<I", 0x12345678))
        assert b"cfabric internal ld" in secs[".rodata"]
        # build-id note is present
        assert secs[".notes"][:4] == _s.pack("<I", 4)
        assert secs[".notes"][12:16] == b"GNU\x00"
        # PT_LOAD at 0x400000
        loads = []
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = \
                _s.unpack_from("<IIQQQQQQ", data, off)
            if p_type == 1:
                loads.append((p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz))
        assert len(loads) == 1, loads
        assert loads[0][0] == 5 and loads[0][2] == 0x400000
        # deterministic output (same inputs -> byte-identical file)
        exe2 = td / "out64b"
        r = run(["kernel", "tool", "ld", "-m", "elf_x86_64", "-z", "noexecstack",
                 "-z", "max-page-size=0x1000", "--build-id=sha1",
                 "--orphan-handling=warn", "-T", "t.lds",
                 "entry.o", "helper.o", "-o", "out64b"], cwd=td)
        assert r.returncode == 0, r.stderr
        assert exe2.read_bytes() == data
        # and it runs: exit code 42 comes from helper via a PC32 relocation
        if sys.platform == "linux" and can_run_x64():
            out = subprocess.run([str(exe)])
            assert out.returncode == 42, out.returncode

        # --- ELF32 i386: --emit-relocs keeps .rel.text with linked offsets
        # and the R_386_32 relocation is applied to the output bytes.
        (td / "entry32.s").write_text(
            "\t.section .text,\"ax\"\n"
            "\t.globl _start\n"
            "_start:\n"
            "\tmov $val, %eax\n"
            "\tret\n"
            "\t.section .rodata,\"a\"\n"
            "\t.globl val\n"
            "val:\n"
            "\t.long 7\n")
        (td / "extra32.s").write_text(
            "\t.section .text.extra,\"ax\"\n"
            "\t.globl extra\n"
            "extra:\n"
            "\tret\n")
        for stem in ("entry32", "extra32"):
            r = subprocess.run([str(CFABRIC), "--arch=i386", "-c",
                                 str(td / f"{stem}.s"), "-o", str(td / f"{stem}.o")],
                                capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
        (td / "t32.lds").write_text(
            "ENTRY(_start)\n"
            "SECTIONS {\n"
            "  . = 0x1000;\n"
            "  .text : { *(.text) *(.text.*) }\n"
            "  .rodata : { *(.rodata) }\n"
            "  _end = .;\n"
            "}\n")
        r = run(["kernel", "tool", "ld", "-m", "elf_i386", "--emit-relocs",
                 "-T", "t32.lds", "entry32.o", "extra32.o", "-o", "out32"], cwd=td)
        assert r.returncode == 0, r.stderr
        d32 = (td / "out32").read_bytes()
        assert d32[:4] == b"\x7fELF" and d32[4] == 1
        assert _s.unpack_from("<H", d32, 18)[0] == 3    # EM_386
        secs32, relocs32 = _elf32_sections(td / "out32")
        assert relocs32, "no relocations kept with --emit-relocs"
        # R_386_32 at .text+1 against `val`, with linked (VMA) offset
        rel_offsets = [(tgt, off, typ) for (tgt, off, typ, _sn, _sx, _sy) in relocs32]
        assert (".text", 0x1001, 1) in rel_offsets, rel_offsets
        val_addr = 0x1000 + len(secs32[".text"])
        assert secs32[".text"] == b"\xb8" + _s.pack("<I", val_addr) + b"\xc3\xc3", \
            secs32[".text"].hex(" ")
        assert secs32[".rodata"] == _s.pack("<I", 7)


def test_code16gcc_c():
    """-m16 (code16gcc) C codegen on IA-32: 16-bit real-mode encodings with
    32-bit operand/address defaults (0x66/0x67 prefixes), memory operands,
    named asm operands, matching constraints and numeric labels."""
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / "c16.c"
        src.write_text(
            "static unsigned short gsw, gcw;\n"
            "int f(int x, unsigned int n)\n"
            "{\n"
            "    unsigned short fsw = 0, fcw = 0;\n"
            "    int y;\n"
            "    unsigned short seg = 0;\n"
            "    asm volatile(\"fninit ; fnstsw %0 ; fnstcw %1\"\n"
            "                 : \"+m\"(fsw), \"+m\"(fcw));\n"
            "    asm volatile(\"btl %2,%1\\n\\tsetc %[_cc_c]\"\n"
            "                 : [_cc_c] \"=qm\"(y) : \"m\"(x), \"Ir\"(3));\n"
            "    asm volatile(\"pushw %%es ; movw %2,%%es ; shrw %%cx ; jnc 1f ; \"\n"
            "                 \"stosw \\n\\t1: rep;stosl ; popw %%es\"\n"
            "                 : \"+D\"(x), \"+c\"(n) : \"bdS\"(seg), \"a\"(0x07200720));\n"
            "    gsw = fsw; gcw = fcw;\n"
            "    return x + y + n;\n"
            "}\n")
        for extra in ([], ["-Os"]):
            obj = td / ("c16_os.o" if extra else "c16.o")
            res = subprocess.run([str(CFABRIC), "--arch=i386", "--grow-buffers", "-m16",
                                  *extra, "-c", str(src), "-o", str(obj)],
                                 capture_output=True, text=True)
            assert res.returncode == 0, res.stderr
            data = obj.read_bytes()
            assert data[:4] == b"\x7fELF" and data[4] == 1 and data[18:20] == b"\x03\x00"
            secs, relocs = _elf32_sections(obj)
            text = b"".join(v for k, v in secs.items() if k.startswith(".text"))
            assert b"\x66\x55\x66\x89\xe5" in text          # pushl %ebp; movl %esp,%ebp
            assert b"\x67\xdd" in text                      # fnstsw (addr32, x87 DD /7)
            assert b"\x67\xd9" in text                      # fnstcw (addr32, x87 D9 /7)
            assert b"\x66\xc3" in text                      # retl in 16-bit mode
            assert b"\x66\x0f\xa3" in text                  # btl (32-bit operand)
            assert b"\x67\x66\x89" in text                  # 32-bit store through 32-bit address
            assert secs.get(".rodata") is not None

        # ILP32 literal types (run under gcc -m32 when available): L/UL are
        # 32-bit, LL/ULL are 64-bit.
        gcc = shutil.which("gcc")
        if gcc:
            lit = td / "lit.c"
            lit.write_text(
                "int test(void) {\n"
                "    if (sizeof(1UL) != 4) return 1;\n"
                "    if (sizeof(1L) != 4) return 2;\n"
                "    if (sizeof(1ULL) != 8) return 3;\n"
                "    if (sizeof(1LL) != 8) return 4;\n"
                "    if (sizeof(0x80000000L) != 4) return 5;\n"
                "    if (sizeof(0x100000000L) != 8) return 6;\n"
                "    if ((0xffffffffUL >> 1) != 0x7fffffffUL) return 7;\n"
                "    if ((0xffffffffffffffffULL >> 32) != 0xffffffffULL) return 8;\n"
                "    if (sizeof(unsigned long) != 4) return 9;\n"
                "    return 0;\n"
                "}\n"
                "int main(void) { return test(); }\n")
            lit_o = td / "lit.o"
            res = subprocess.run([str(CFABRIC), "--arch=i386", "-Os", "-c", str(lit),
                                  "-o", str(lit_o)], capture_output=True, text=True)
            assert res.returncode == 0, res.stderr
            start = td / "start32.S"
            start.write_text(".globl _start\n_start:\n call main\n"
                              " mov %eax,%ebx\n mov $1,%eax\n int $0x80\n")
            start_o = td / "start32.o"
            r = subprocess.run([gcc, "-m32", "-nostdlib", "-c", str(start),
                                 "-o", str(start_o)], capture_output=True, text=True)
            if r.returncode == 0:
                exe = td / "lit32"
                r = subprocess.run([gcc, "-m32", "-nostdlib", str(start_o), str(lit_o),
                                     "-o", str(exe)], capture_output=True, text=True)
                if r.returncode == 0:
                    out = subprocess.run([str(exe)])
                    assert out.returncode == 0, out.returncode


def test_code16_branch_relax_and_indirect_call_prefix():
    """-m16 forward branches relax to rel8 (including shared epilogues), and
    an indirect call through an absolute memory operand keeps the 32-bit
    operand-size prefix: 67 66 FF 15 disp32."""
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / "br16.c"
        src.write_text(
            "int choose(int x) { if (x > 3) return x + 10; return x - 5; }\n"
            "int (*hook)(int);\n"
            "int call_hook(int x) { return hook(x); }\n")
        obj = td / "br16.o"
        res = subprocess.run([str(CFABRIC), "--arch=i386", "--grow-buffers",
                              "-m16", "-Os", "-c", str(src), "-o", str(obj)],
                             capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        secs, _ = _elf32_sections(obj)
        choose = secs.get(".text.choose", b"")
        hook = secs.get(".text.call_hook", b"")
        assert choose.startswith(b"\x66\x55\x66\x89\xe5")
        assert b"\x0f\x8e" not in choose and b"\x0f\x8f" not in choose
        assert b"\x7e" in choose or b"\x7f" in choose  # short jcc, no rel16
        assert b"\xeb" in choose                      # short jmp (shared epilogue)
        assert b"\x67\x66\xff\x15" in hook           # call dword ptr ds:[abs32]


def test_elf32_local_only_symtab_sh_info():
    """ELF32 symtab sh_info is the index of the first non-local symbol; when
    every symbol is local it must be the symbol count, never 0."""
    import struct
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / "local.c"
        src.write_text("static int helper(int x) { return x + 1; }\n")
        obj = td / "local.o"
        res = subprocess.run([str(CFABRIC), "--arch=i386", "-c", str(src),
                              "-o", str(obj)], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        data = obj.read_bytes()
        shoff, = struct.unpack_from("<I", data, 0x20)
        shentsize, shnum = struct.unpack_from("<HH", data, 0x2e)
        sym_info = None
        sym_count = None
        for i in range(shnum):
            sh = struct.unpack_from("<IIIIIIIIII", data, shoff + i * shentsize)
            if sh[1] == 2:  # SHT_SYMTAB
                sym_info = sh[7]
                sym_count = sh[5] // 16
                break
        assert sym_info is not None and sym_count is not None
        assert sym_info == sym_count > 0


def test_elf32_named_sections():
    """__attribute__((section(...))) on IA-32 ELF objects: functions land in
    the named code section, variables in the named data section with their
    relocations in a matching .rel section."""
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / "named.c"
        src.write_text(
            "struct card { const char *name; int (*init)(void); };\n"
            "static int vga_init(void) { return 7; }\n"
            "static struct card video_vga __attribute__((section(\".videocards\"))) =\n"
            "    { \"vga\", vga_init };\n"
            "__attribute__((section(\".inittext\"))) static __attribute__((noinline))\n"
            "int early_putchar(int c) { return c + 1; }\n"
            "int entry(void) { return video_vga.init() + early_putchar(1); }\n")
        obj = td / "named.o"
        res = subprocess.run([str(CFABRIC), "--arch=i386", "--grow-buffers", "-m16",
                              "-c", str(src), "-o", str(obj)],
                             capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        secs, relocs = _elf32_sections(obj)
        assert ".inittext" in secs and ".videocards" in secs, sorted(secs)
        assert len(secs[".videocards"]) == 8
        vc_rels = [r for r in relocs if r[0] == ".videocards"]
        assert len(vc_rels) == 2 and all(r[2] == 1 for r in vc_rels), vc_rels
        syms = {}
        data = obj.read_bytes()
        # parse ELF32 symtab to check exported functions and custom section syms
        import struct as _s
        e_shoff, = _s.unpack_from("<I", data, 0x20)
        e_shentsize, e_shnum, e_shstrndx = _s.unpack_from("<HHH", data, 0x2E)
        shs = [_s.unpack_from("<IIIIIIIIII", data, e_shoff + i * e_shentsize)
               for i in range(e_shnum)]
        shstr = data[shs[e_shstrndx][4]:shs[e_shstrndx][4] + shs[e_shstrndx][5]]
        by_name = {shstr[h[0]:shstr.index(b"\0", h[0])].decode(): h for h in shs}
        symtab = by_name[".symtab"]
        strtab = by_name[".strtab"]
        st = data[strtab[4]:strtab[4] + strtab[5]]
        for i in range(symtab[5] // 16):
            ent = data[symtab[4] + i * 16: symtab[4] + (i + 1) * 16]
            nm, val, sz, info, other, ndx = _s.unpack("<IIIBBH", ent)
            name = st[nm:st.index(b"\0", nm)].decode() if nm else ""
            if name:
                syms[name] = (ndx, val)
        assert "entry" in syms
        assert ("vga_init" in syms) or any("cf.static.fn" in k for k in syms)


def test_pie_absolute_fold_and_regparm():
    # `&sym +/- const` folds to an absolute materialization (movabs +
    # R_X86_64_64) for absolute-linked early-boot code, but must stay
    # PC-relative under -fPIE: the compressed -pie link rejects ABS64
    # text relocations (misc.o vs __sl_ static locals).
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / "fold.c"
        src.write_text(
            "static const unsigned short lbase[4] = {3,4,5,6};\n"
            "int f(void){ const unsigned short *base = lbase; base -= 3;"
            " return base[3]; }\n"
            "int main(void){ return f()==3?0:1; }\n")
        for extra, expect_abs, tag in ((["-fPIE"], False, "pie"), ([], True, "abs")):
            obj = td / f"fold_{tag}.o"
            res = subprocess.run([str(CFABRIC), *extra, "-c", str(src), "-o", str(obj)],
                                 capture_output=True, text=True)
            assert res.returncode == 0, res.stderr
            if sys.platform.startswith("linux"):
                types = _elf_rela_types(obj)
                assert (1 in types) == expect_abs, (tag, types)  # 1 == R_X86_64_64

        # -fPIE object is position-independent and runs correctly.
        exe = td / "fold_pie"
        res = subprocess.run([str(CFABRIC), "-fPIE", "--exe", str(src), "-o", str(exe)],
                             capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        assert subprocess.run([str(exe)]).returncode == 0

        # Nested ternaries in static initializers: a parenthesized
        # conditional yes-branch followed by a binary operator
        # (`cond ? ((0 ? 0 : 5) + 1) : 7`, the shape of order_base_2()
        # after macro expansion) must reparse through the const parser.
        tern = td / "tern.c"
        tern.write_text(
            "long a=(long)(1 ? ((0 ? 0 : 5) + 1) : 7);\n"
            "long b=(long)((__builtin_constant_p(2) ? (((2) == 0 || (2) == 1)"
            " ? 0 : 3) : 7) + 1);\n"
            # __seg_gs named-address-space qualifier in typeof() (kernel
            # asm/current.h percpu form) must parse; full segment-displaced
            # codegen for CONFIG_SMP percpu remains unsupported.
            "struct T { long x; };\n"
            "extern __typeof__(struct T __seg_gs) t;\n"
            "long c;\n"
            "long f(void){ return *(long*)&t.x; }\n")
        res = subprocess.run([str(CFABRIC), "-c", str(tern), "-o", str(td / "tern.o")],
                             capture_output=True, text=True)
        assert res.returncode == 0, res.stderr

        # -m16 (code16gcc) on i386: code is emitted for 16-bit mode with
        # 0x66 operand-size prefixes for the backend's 32-bit register model.
        res = subprocess.run([str(CFABRIC), "--arch=i386", "-m16", "-c", str(src),
                              "-o", str(td / "x16.o")],
                             capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        x16 = (td / "x16.o").read_bytes()
        assert x16[:4] == b"\x7fELF" and x16[4] == 1 and x16[18:20] == b"\x03\x00"
        assert b"\x66\x55\x66\x89\xe5" in x16   # pushl %ebp; movl %esp,%ebp

        # -mregparm=3 on i386: first integer arguments travel in
        # eax/edx/ecx on both sides of the call (functional check via a
        # nostdlib link when gcc -m32 is usable, disassembly-free).
        a_src = td / "rp_a.c"
        b_src = td / "rp_b.c"
        a_src.write_text("int f3(int,int,int);"
                         "int main(void){return f3(1,2,3)==321?0:1;}\n")
        b_src.write_text("__attribute__((noinline)) int f3(int a,int b,int c)"
                         "{return a+b*10+c*100;}\n")
        objs = []
        for sfx, s in (("a", a_src), ("b", b_src)):
            o = td / f"rp_{sfx}.o"
            res = subprocess.run([str(CFABRIC), "--arch=i386", "-mregparm=3",
                                  "-c", str(s), "-o", str(o)],
                                 capture_output=True, text=True)
            assert res.returncode == 0, res.stderr
            hdr = o.read_bytes()
            assert hdr[4] == 1 and hdr[18:20] == b"\x03\x00"  # ELF32, EM_386
            objs.append(o)
        gcc = shutil.which("gcc")
        if gcc:
            start = td / "start32.S"
            start.write_text(".globl _start\n_start:\n call main\n"
                             " mov %eax,%ebx\n mov $1,%eax\n int $0x80\n")
            so = td / "start32.o"
            r = subprocess.run([gcc, "-m32", "-nostdlib", "-c", str(start), "-o", str(so)],
                               capture_output=True, text=True)
            if r.returncode == 0:
                exe32 = td / "rp32"
                r = subprocess.run([gcc, "-m32", "-nostdlib", str(so), *[str(o) for o in objs],
                                    "-o", str(exe32)], capture_output=True, text=True)
                if r.returncode == 0:
                    assert subprocess.run([str(exe32)]).returncode == 0


def _elf32_sections(path):
    """(sections, relocs) for an ELF32 LE object: name->bytes, and a list of
    (target_section, type, sym_name, sym_shndx, sym_type)."""
    import struct as _s
    data = Path(path).read_bytes()
    assert data[:4] == b"\x7fELF" and data[4] == 1 and data[5] == 1  # 32-bit LE
    e_shoff, = _s.unpack_from("<I", data, 0x20)
    e_shentsize, e_shnum, e_shstrndx = _s.unpack_from("<HHH", data, 0x2E)
    secs = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        name, typ = _s.unpack_from("<II", data, off)
        secoff, secsize = _s.unpack_from("<II", data, off + 16)
        secs.append((name, typ, secoff, secsize))
    shstr_off, shstr_size = secs[e_shstrndx][2], secs[e_shstrndx][3]
    shstr = data[shstr_off:shstr_off + shstr_size]

    def sname(n):
        return shstr[n:shstr.index(b"\0", n)].decode()

    by_name = {sname(n): data[o:o + s] for (n, t, o, s) in secs}
    syms = []
    strtab = by_name.get(".strtab", b"\0")
    if ".symtab" in by_name:
        raw = by_name[".symtab"]
        for i in range(len(raw) // 16):
            nm, _v, _sz, info, _oth, shndx = _s.unpack_from("<IIIBBH", raw, i * 16)
            sname_i = strtab[nm:strtab.index(b"\0", nm)].decode() if nm else ""
            syms.append((sname_i, shndx, info & 0xF))
    relocs = []
    for (n, typ, o, s) in secs:
        if typ != 9:  # SHT_REL
            continue
        tgt = sname(n)
        tgt = tgt[4:] if tgt.startswith(".rel.") else tgt
        for j in range(s // 8):
            r_off, r_info = _s.unpack_from("<II", data, o + j * 8)
            sn, shndx, styp = syms[r_info >> 8] if (r_info >> 8) < len(syms) else ("", 0, 0)
            relocs.append((tgt, r_off, r_info & 0xFF, sn, shndx, styp))
    return by_name, relocs


def test_code16_assembler():
    # Standalone .code16 assembly (kernel realmode/boot objects): native
    # 16-bit addressing, 66/67 prefix discipline, rel16 branches, ABS16
    # relocs, cross-section numeric labels, conditional macros, and
    # non-executable align padding (zeros, not 0x90).
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / "rm16.s"
        src.write_text(
            "\t.code16\n"
            "\t.text\n"
            "\t.globl rm_start\n"
            "\t.type rm_start, @function\n"
            "rm_start:\n"
            "\tpushl %ebp\n"
            "\tmovl %esp, %ebp\n"
            "\tmovw $0x1234, %ax\n"
            "\tmovw %bx, %cx\n"
            "\tmovw 0x10(%bp), %cx\n"
            "\tmovw %bx, 0x20(%di)\n"
            "\tmovb %al, %ah\n"
            "\taddw $3, %ax\n"
            "\tcmpw $0x100, %ax\n"
            "\tje done\n"
            "\tcall ext_func\n"
            "done:\n"
            "\tpopl %ebp\n"
            "\tlret\n"
            "\t.data\n"
            "\t.globl rm_data\n"
            "rm_data:\n"
            "\t.word ext_func\n"
            "\t.long (1*8)\n"
            "\t.section \".rodata\", \"a\"\n"
            "\t.byte 1\n"
            "\t.balign 16\n"
            "\t.byte 2\n"
            ".macro PICK v=0\n"
            "\t.if \\v\n"
            "\t.byte 0xaa\n"
            "\t.else\n"
            "\t.byte 0xbb\n"
            "\t.endif\n"
            ".endm\n"
            "\t.byte 3\n"
            "\tPICK\n"
            "\tPICK v=1\n")
        obj = td / "rm16.o"
        res = subprocess.run([str(CFABRIC), "--arch=i386", "-c", str(src),
                              "-o", str(obj)], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        data = obj.read_bytes()
        assert data[18:20] == b"\x03\x00"  # EM_386
        secs, relocs = _elf32_sections(obj)
        text = secs[".text"]
        assert b"\x66\x55" in text          # pushl %ebp in .code16
        assert b"\x66\x89\xe5" in text      # movl %esp, %ebp
        assert b"\xb8\x34\x12" in text      # movw $0x1234, %ax (no 66)
        assert b"\x8b\x4e\x10" in text      # movw 0x10(%bp), %cx native16
        assert b"\x89\x5d\x20" in text      # movw %bx, 0x20(%di) native16
        assert b"\x88\xc4" in text          # movb %al, %ah
        assert b"\x0f\x84" in text          # je rel16 (far form)
        reltypes = {(t, typ) for (t, _o, typ, _s, _n, _k) in relocs}
        assert (".text", 21) in reltypes    # R_386_PC16 for call ext_func
        assert (".data", 20) in reltypes    # R_386_16 for .word ext_func
        ro = secs[".rodata"]
        assert ro[0] == 1 and ro[1:16] == b"\0" * 15 and ro[16] == 2
        assert ro[17] == 3 and ro[18] == 0xBB and ro[19] == 0xAA

        # system / x87 instructions used by the setup C inline asm
        src_sys = td / "rm16sys.s"
        src_sys.write_text(
            "\t.code16\n"
            "\t.text\n"
            "\t.globl sys_insns\n"
            "sys_insns:\n"
            "\tmov %cr0, %eax\n"
            "\tmov %eax, %cr0\n"
            "\tfninit ; fnstsw (%ebp) ; fnstcw (%ebp)\n"
            "\tlgdtl (%ebp)\n"
            "\tlidtl (%ebp)\n"
            "\tlcallw *(%ebp)\n"
            "\tpushw %es\n"
            "\tpopw %es\n")
        objs = td / "rm16sys.o"
        res = subprocess.run([str(CFABRIC), "--arch=i386", "-c", str(src_sys),
                              "-o", str(objs)], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        _secs_sys, _ = _elf32_sections(objs)
        tsys = _secs_sys[".text"]
        # GAS encodings (see the assembler audit); fninit is db e3, then
        # fnstsw/fnstcw memory forms are DD /7 and D9 /7 with 67 66 prefixes.
        assert tsys.startswith(bytes.fromhex("0f20c0 0f22c0 dbe3 67dd7d00 67d97d00"
                                              " 67660f015500 67660f015d00 67ff5d00 06 07")), \
            tsys.hex(" ")

        # cross-section numeric label: ljmpw in .text32 -> `1:` in .text
        src2 = td / "xsec.s"
        src2.write_text(
            "\t.code32\n"
            "\t.section \".text32\", \"ax\"\n"
            "\t.globl f32\n"
            "f32:\n"
            "\tljmpw $8, $1f\n"
            "\t.section \".text\", \"ax\"\n"
            "\t.code16\n"
            "1:\n"
            "\tlret\n")
        obj2 = td / "xsec.o"
        res = subprocess.run([str(CFABRIC), "--arch=i386", "-c", str(src2),
                              "-o", str(obj2)], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        _secs2, relocs2 = _elf32_sections(obj2)
        assert any(t == ".text32" and typ == 20 and shndx != 0
                   for (t, _o, typ, _s, shndx, _k) in relocs2), relocs2

        # .octa emits the full 128-bit little-endian constant
        src3 = td / "octa.s"
        src3.write_text(
            "\t.text\n"
            "\t.globl f\n"
            "f:\n"
            "\tret\n"
            "\t.section \".rodata\", \"a\"\n"
            "\t.globl K\n"
            "K:\n"
            "\t.octa 0x6b20657479622d323320646e61707865\n")
        obj3 = td / "octa.o"
        res = subprocess.run([str(CFABRIC), "--arch=x64", "-c", str(src3),
                              "-o", str(obj3)], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        hdr = obj3.read_bytes()
        assert hdr[4] == 2  # ELF64
        assert bytes.fromhex("657870616e642033322d62797465206b") in hdr


def _elf64_sections(path):
    """(sections by name, symbol name -> value) for an ELF64 LE object."""
    import struct as _s
    data = Path(path).read_bytes()
    assert data[:4] == b"\x7fELF" and data[4] == 2 and data[5] == 1
    e_shoff, = _s.unpack_from("<Q", data, 0x28)
    e_shentsize, e_shnum, e_shstrndx = _s.unpack_from("<HHH", data, 0x3A)
    secs = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        name, _typ = _s.unpack_from("<II", data, off)
        secoff, secsize = _s.unpack_from("<QQ", data, off + 24)
        secs.append((name, secoff, secsize))
    shstr_off, shstr_size = secs[e_shstrndx][1], secs[e_shstrndx][2]
    shstr = data[shstr_off:shstr_off + shstr_size]
    by_name = {}
    for (n, o, s) in secs:
        by_name[shstr[n:shstr.index(b"\0", n)].decode()] = data[o:o + s]
    syms = {}
    strtab = by_name.get(".strtab", b"\0")
    raw = by_name.get(".symtab", b"")
    for i in range(len(raw) // 24):
        nm, _info, _oth, _ndx, val = _s.unpack_from("<IBBHq", raw, i * 24) \
            if False else _s.unpack_from("<I", raw, i * 24)[0], None, None, None, \
            _s.unpack_from("<Q", raw, i * 24 + 8)[0]
        if nm:
            syms[strtab[nm:strtab.index(b"\0", nm)].decode()] = val
    return by_name, syms


def test_asm_altinstr_and_encodings():
    # ALTERNATIVE padding pattern: GAS relational operators yield -1/0,
    # so -(((repl-orig) > 0) * (repl-orig)) is a positive .skip count;
    # the explicit 0x90 fill must be honored (not zero padding) and the
    # .altinstructions lengths must match the padded field sizes.
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / "alt.s"
        src.write_text(
            "\t.macro altinstr_entry orig alt ft orig_len alt_len\n"
            "\t.long \\orig - .\n"
            "\t.long \\alt - .\n"
            "\t.word \\ft\n"
            "\t.byte \\orig_len\n"
            "\t.byte \\alt_len\n"
            "\t.endm\n"
            "\t.text\n"
            "\t.globl f\n"
            "f:\n"
            "\tcall fwd\n"
            "740:\n"
            "741:\n"
            "\t.skip -(((744f-743f)-(741b-740b)) > 0) * "
            "((744f-743f)-(741b-740b)),0x90\n"
            "742:\n"
            "\t.pushsection .altinstructions,\"a\"\n"
            "\taltinstr_entry 740b,743f,0x1234,742b-740b,744f-743f\n"
            "\t.popsection\n"
            "\t.pushsection .altinstr_replacement,\"ax\"\n"
            "743:\n"
            "\tmov $1, %eax\n"
            "744:\n"
            "\t.popsection\n"
            "fwd:\n"
            "\tmovzbl %sil, %ecx\n"
            "\trdgsbase %rbx\n"
            "\twrfsbase %rax\n"
            "\tsysretq\n"
            "\tret\n")
        obj = td / "alt.o"
        res = subprocess.run([str(CFABRIC), "--arch=x64", "-c", str(src),
                              "-o", str(obj)], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        secs, syms = _elf64_sections(obj)
        text = secs[".text"]
        # call fwd at offset 0 (after endbr-less entry): disp lands on fwd
        assert text[0] == 0xE8
        disp = int.from_bytes(text[1:5], "little", signed=True)
        assert 5 + disp == syms["fwd"], (disp, syms)
        # .skip padding is 0x90 nops filling orig..742, lengths agree
        assert text[5:syms["fwd"]] == b"\x90" * (syms["fwd"] - 5)
        alt = secs[".altinstructions"]
        assert len(alt) == 12
        assert alt[10] == 5 and alt[11] == 5, alt.hex()  # instr_len, repl_len
        # movzbl %sil needs a REX byte (else it reads %dh)
        assert b"\x40\x0f\xb6\xce" in text
        assert b"\xf3\x48\x0f\xae\xcb" in text   # rdgsbase %rbx (/1)
        assert b"\xf3\x48\x0f\xae\xd0" in text   # wrfsbase %rax (/2)
        assert b"\x48\x0f\x07" in text           # sysretq (REX.W)


def test_no_arguments():
    res = run([])
    assert res.returncode == 2, f"expected exit 2, got {res.returncode}"
    assert res.stdout == ""
    assert "Usage: cfpkg" in res.stderr


def test_unknown_command():
    res = run(["frobnicate"])
    assert res.returncode == 2
    assert res.stdout == ""
    assert "unknown command 'frobnicate'" in res.stderr
    assert "Try 'cfpkg --help'" in res.stderr


def test_unknown_option():
    res = run(["--definitely-not-an-option"])
    assert res.returncode == 2
    assert res.stdout == ""
    assert "unknown option '--definitely-not-an-option'" in res.stderr


def test_extra_arguments():
    res = run(["--version", "extra"])
    assert res.returncode == 2
    assert res.stdout == ""
    assert "unexpected argument 'extra'" in res.stderr


def test_selftest():
    assert SELFTEST.is_file(), f"missing selftest binary: {SELFTEST} (run: make test-cfpkg)"
    res = subprocess.run([str(SELFTEST)], capture_output=True, text=True, cwd=ROOT)
    assert res.returncode == 0, f"selftest failed:\n{res.stdout}\n{res.stderr}"
    match = re.search(r"cfpkg selftest: (\d+) checks passed", res.stdout)
    assert match, f"unexpected selftest output: {res.stdout!r}"
    assert int(match.group(1)) > 200
    assert res.stderr == "", f"selftest wrote stderr: {res.stderr!r}"


def test_new_build_run_clean():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        res = run(["new", "demo"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Created binary package 'demo'" in res.stdout
        demo = tmp / "demo"
        manifest = (demo / "cfpkg.toml").read_text()
        assert 'name = "demo"' in manifest
        assert 'language = "rust"' in manifest
        assert (demo / "src" / "main.rs").is_file()

        res = run(["build"], cwd=demo)
        assert res.returncode == 0, res.stderr
        dev_bin = demo / "target" / "host" / "dev" / "bin" / "demo"
        assert dev_bin.is_file()
        assert os.access(dev_bin, os.X_OK)
        direct = subprocess.run([str(dev_bin)], capture_output=True, text=True)
        assert direct.returncode == 0
        assert direct.stdout.strip() == "Hello, world!"

        lock = (demo / "cfpkg.lock").read_text()
        assert 'name = "demo"' in lock
        assert 'path = "."' in lock
        assert re.search(r'checksum = "[0-9a-f]{64}"', lock)

        res = run(["run"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "Hello, world!\n", repr(res.stdout)
        assert "Fresh demo v0.1.0 (dev)" in res.stderr
        assert "Compiling" not in res.stderr

        mtime = dev_bin.stat().st_mtime_ns
        res = run(["b"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "Fresh demo v0.1.0 (dev)" in res.stderr
        assert dev_bin.stat().st_mtime_ns == mtime

        res = run(["b", "-r"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "Compiling demo v0.1.0 (release)" in res.stderr

        res = run(["run", "--release"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "Hello, world!\n"
        rel_bin = demo / "target" / "host" / "release" / "bin" / "demo"
        assert rel_bin.is_file()
        assert "Fresh demo v0.1.0 (release)" in res.stderr

        res = run(["clean"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert not (demo / "target").exists()
        res = run(["clean"], cwd=demo)
        assert res.returncode == 0, res.stderr


def test_new_existing_path_fails():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "demo").mkdir()
        res = run(["new", "demo"], cwd=tmp)
        assert res.returncode != 0
        assert "already exists" in res.stderr

        res = run(["new", "bad.name"], cwd=tmp)
        assert res.returncode != 0
        assert "invalid package name" in res.stderr

        res = run(["new"], cwd=tmp)
        assert res.returncode == 2
        assert "missing package path" in res.stderr


def test_scaffold_variants():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)

        res = run(["new", "--lib", "libpkg"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Created library package 'libpkg'" in res.stdout
        libpkg = tmp / "libpkg"
        manifest = (libpkg / "cfpkg.toml").read_text()
        assert 'kind = "lib"' in manifest
        assert (libpkg / "src" / "lib.rs").is_file()
        assert not (libpkg / "src" / "main.rs").exists()
        res = run(["test"], cwd=libpkg)
        assert res.returncode == 0, res.stderr
        assert "test result: ok. 1 passed" in res.stdout
        res = run(["check"], cwd=libpkg)
        assert res.returncode == 0, res.stderr
        res = run(["build"], cwd=libpkg)
        assert res.returncode == 0, res.stderr
        obj = libpkg / "target" / "host" / "dev" / "lib" / "liblibpkg.o"
        assert obj.stat().st_size > 0
        res = run(["build", "--lib"], cwd=libpkg)
        assert res.returncode == 0 and "Fresh libpkg" in res.stderr, res.stderr
        if sys.platform == "darwin":
            for version, expected in (("13.0", None), ("14.0", "Compiling"), ("14.0", "Fresh")):
                env = dict(os.environ, MACOSX_DEPLOYMENT_TARGET=version)
                res = run(["build", "--lib"], cwd=libpkg, env=env)
                assert res.returncode == 0, res.stderr
                if expected:
                    assert f"{expected} libpkg" in res.stderr, res.stderr
        obj.unlink()
        res = run(["build"], cwd=libpkg)
        assert res.returncode == 0 and obj.is_file(), res.stderr
        res = run(["run"], cwd=libpkg)
        assert res.returncode != 0 and "cannot run a library" in res.stderr

        res = run(["new", "--bin", "binpkg"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Created binary package 'binpkg'" in res.stdout
        assert (tmp / "binpkg" / "src" / "main.rs").is_file()

        res = run(["new", "--name", "custom-name", "weird-dir"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        custom = tmp / "weird-dir"
        assert 'name = "custom-name"' in (custom / "cfpkg.toml").read_text()
        res = run(["run"], cwd=custom)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "Hello, world!\n"

        # init --lib preserves existing library source.
        existing = tmp / "existing-lib"
        (existing / "src").mkdir(parents=True)
        (existing / "src" / "lib.rs").write_text(
            "pub fn value() -> i32 { 7 }\n"
        )
        res = run(["init", "--lib"], cwd=existing)
        assert res.returncode == 0, res.stderr
        assert "Initialized library package 'existing-lib'" in res.stdout
        assert 'kind = "lib"' in (existing / "cfpkg.toml").read_text()
        assert (existing / "src" / "lib.rs").read_text() == (
            "pub fn value() -> i32 { 7 }\n"
        )

        res = run(["init", "--name", "renamed", "another"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert (tmp / "another" / "src" / "main.rs").is_file()
        assert 'name = "renamed"' in (
            tmp / "another" / "cfpkg.toml"
        ).read_text()

        # Workspace scaffolding for new and init.
        res = run(["new", "--workspace", "ws"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Created workspace at ws" in res.stdout
        ws = tmp / "ws"
        assert (ws / "crates").is_dir()
        assert 'members = ["crates/*"]' in (ws / "cfpkg.toml").read_text()
        res = run(["new", "--name", "member", "crates/app"], cwd=ws)
        assert res.returncode == 0, res.stderr
        res = run(["run"], cwd=ws)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "Hello, world!\n"

        existing_ws = tmp / "existing-ws"
        existing_ws.mkdir()
        (existing_ws / "README.md").write_text("keep me\n")
        res = run(["init", "--workspace"], cwd=existing_ws)
        assert res.returncode == 0, res.stderr
        assert "Initialized workspace at ." in res.stdout
        assert (existing_ws / "README.md").read_text() == "keep me\n"
        assert 'members = ["crates/*"]' in (
            existing_ws / "cfpkg.toml"
        ).read_text()
        assert (existing_ws / "crates").is_dir()
        res = run(["new", "crates/app"], cwd=existing_ws)
        assert res.returncode == 0, res.stderr
        member = existing_ws / "crates/app"
        (member / "cfpkg.toml").rename(member / "cfabric.toml")
        res = run(["build"], cwd=existing_ws)
        assert res.returncode == 0, res.stderr
        assert (existing_ws / "target" / "host" / "dev" / "bin" / "app").is_file()

        res = run(["init", "--workspace"], cwd=existing_ws)
        assert res.returncode != 0
        assert "already exists" in res.stderr

        # Option validation.
        res = run(["new", "--lib", "--bin", "bad"], cwd=tmp)
        assert res.returncode == 2
        assert "cannot be combined" in res.stderr
        res = run(["new", "--workspace", "--lib", "bad2"], cwd=tmp)
        assert res.returncode == 2
        assert "cannot be combined" in res.stderr
        res = run(["new", "--name", "bad.name", "bad3"], cwd=tmp)
        assert res.returncode == 2
        assert "invalid package name" in res.stderr
        res = run(["new", "--name"], cwd=tmp)
        assert res.returncode == 2
        assert "--name requires a package name" in res.stderr
        res = run(["init", "--bad-option"], cwd=tmp)
        assert res.returncode == 2
        assert "unknown option" in res.stderr


def test_init_preserves_source():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        project = tmp / "existing"
        project.mkdir()
        (project / "src").mkdir()
        (project / "src" / "main.rs").write_text(
            'fn main() -> i32 {\n    println!("custom");\n    0\n}\n'
        )
        res = run(["init"], cwd=project)
        assert res.returncode == 0, res.stderr
        assert (project / "cfpkg.toml").is_file()
        assert 'name = "existing"' in (project / "cfpkg.toml").read_text()
        res = run(["run"], cwd=project)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "custom\n"

        res = run(["init"], cwd=project)
        assert res.returncode != 0
        assert "already exists" in res.stderr

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        res = run(["init", "fresh"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        fresh = tmp / "fresh"
        assert (fresh / "cfpkg.toml").is_file()
        assert (fresh / "src" / "main.rs").is_file()
        res = run(["run"], cwd=fresh)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "Hello, world!\n"


def test_manifest_precedence():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        app = root / "app"
        write_project(app, simple_manifest("legacy"))
        legacy = app / "cfabric.toml"
        preferred = app / "cfpkg.toml"
        assert run(["init"], app).returncode != 0
        assert not preferred.exists()
        preferred.write_text("invalid TOML")
        result = run(["build"], app / "src")
        assert result.returncode != 0 and "cfpkg.toml:1:" in result.stderr, result
        preferred.write_text(simple_manifest("app"))
        write_project(root / "base", simple_manifest("base").replace('"bin"', '"lib"'), None)
        (root / "base/src/lib.rs").write_text("pub fn value() -> i32 { 1 }")
        result = run(["add", "base", "--path", "../base"], app)
        assert result.returncode == 0, result.stderr
        assert 'base = { path = "../base" }' in preferred.read_text()
        assert legacy.read_text() == simple_manifest("legacy")


def test_build_from_subdirectory():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(tmp / "demo", simple_manifest("demo"))
        res = run(["build"], cwd=tmp / "demo" / "src")
        assert res.returncode == 0, res.stderr
        assert (tmp / "demo" / "target" / "host" / "dev" / "bin" / "demo").is_file()


def test_build_failures():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0
        assert "could not find cfpkg.toml or cfabric.toml" in res.stderr

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(tmp, "[package]\nname = \n")
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0
        assert re.search(r"cfabric\.toml:2:\d+: error: expected a value", res.stderr), res.stderr

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(tmp, "[package]\nversion = \"0.1.0\"\nlanguage = \"rust\"\n")
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0
        assert "cfabric.toml:1:" in res.stderr
        assert "missing required key 'package.name'" in res.stderr

    cases = [
        ("[package]\nname = \"bad name\"\nversion = \"0.1.0\"\nlanguage = \"rust\"\n",
         "invalid package name"),
        ("[package]\nname = \"demo\"\nversion = \"1.2\"\nlanguage = \"rust\"\n",
         "invalid package version"),
        ("[package]\nname = \"demo\"\nversion = \"0.1.0\"\nlanguage = \"unknown_language\"\n",
         "unsupported language"),
        (simple_manifest(extra="edition = \"2021\"\n"), "unknown key 'package.edition'"),
        (simple_manifest(extra="[dependencies]\nutil = { path = \"../util\", bogus = \"1\" }\n"),
         "unknown key 'dependencies.util.bogus'"),
        (simple_manifest(extra="[dependencies]\nutil = \"../util\"\n"),
         "must be a table with path, version or git"),
        (simple_manifest(extra="[features]\nffi = [\"missing\"]\n"),
         "unknown feature 'missing'"),
        (simple_manifest(extra="[target.wasm]\nbackend = \"jvm\"\n"),
         "invalid target.wasm.backend"),
        (simple_manifest(extra="[profile.dev]\nopt = 1\n"), "unknown key 'profile.dev.opt'"),
        (simple_manifest("demo", "[[bin]]\npath = \"../main.rs\"\n"),
         "invalid binary path"),
    ]
    for manifest, needle in cases:
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            write_project(tmp, manifest)
            res = run(["build"], cwd=tmp)
            assert res.returncode != 0, f"{needle}: unexpectedly succeeded"
            assert re.search(r"cfabric\.toml:\d+:\d+: error:", res.stderr), res.stderr
            assert needle in res.stderr, f"{needle}: {res.stderr!r}"

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(tmp, simple_manifest("demo"), source=None)
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0
        assert "source file 'src/main.rs' not found" in res.stderr

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(
            tmp,
            simple_manifest("demo"),
            source="fn main() -> i32 {\n    let x: i32 = ;\n    0\n}\n",
        )
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0
        assert res.stderr, "expected compiler diagnostics"
        assert not (tmp / "target" / "host" / "dev" / "bin" / "demo").exists()


def write_lib(root, name, source, deps=""):
    root.mkdir(parents=True, exist_ok=True)
    (root / "src").mkdir(exist_ok=True)
    manifest = (
        "[package]\n"
        f'name = "{name}"\n'
        'version = "0.1.0"\n'
        'language = "rust"\n'
        'kind = "lib"\n'
        + deps
    )
    (root / "cfabric.toml").write_text(manifest)
    (root / "src" / "lib.rs").write_text(source)



def write_cargo_lib(root, name, version, source, lib_path=None, deps=""):
    root.mkdir(parents=True, exist_ok=True)
    src_dir = (root / Path(lib_path).parent) if lib_path else (root / "src")
    src_dir.mkdir(parents=True, exist_ok=True)
    lib_file = root / (lib_path or "src/lib.rs")
    lib_file.write_text(source)
    manifest = (
        "[package]\n"
        f'name = "{name}"\n'
        f'version = "{version}"\n'
        + deps
    )
    if lib_path:
        manifest += f'\n[lib]\npath = "{lib_path}"\n'
    (root / "Cargo.toml").write_text(manifest)


def write_crate_archive(cache_dir, name, version, source, deps=""):
    """Write a minimal Cargo .crate archive without invoking cargo."""
    cache_dir.mkdir(parents=True, exist_ok=True)
    path = cache_dir / f"{name}-{version}.crate"
    manifest = (
        "[package]\n"
        f'name = "{name}"\n'
        f'version = "{version}"\n'
        + deps
    ).encode()
    files = {
        "Cargo.toml": manifest,
        "src/lib.rs": source.encode(),
    }
    with tarfile.open(path, "w:gz") as tar:
        for rel, data in files.items():
            info = tarfile.TarInfo(f"{name}-{version}/{rel}")
            info.size = len(data)
            info.mode = 0o644
            tar.addfile(info, io.BytesIO(data))
    return path


def cargo_sparse_path(name):
    n = len(name)
    if n == 1:
        return f"1/{name}"
    if n == 2:
        return f"2/{name}"
    if n == 3:
        return f"3/{name[0]}/{name}"
    return f"{name[:2]}/{name[2:4]}/{name}"


def add_online_index_line(index_dir, name, version, crate_path, yanked=False):
    index_file = index_dir / cargo_sparse_path(name)
    index_file.parent.mkdir(parents=True, exist_ok=True)
    record = {
        "name": name,
        "vers": version,
        "deps": [],
        "cksum": hashlib.sha256(crate_path.read_bytes()).hexdigest(),
        "features": {},
        "yanked": yanked,
    }
    with index_file.open("a") as handle:
        handle.write(json.dumps(record, separators=(",", ":")) + "\n")


def write_app(root, name, source, deps=""):
    root.mkdir(parents=True, exist_ok=True)
    (root / "src").mkdir(exist_ok=True)
    manifest = (
        "[package]\n"
        f'name = "{name}"\n'
        'version = "0.1.0"\n'
        'language = "rust"\n'
        'kind = "bin"\n'
        + deps
    )
    (root / "cfabric.toml").write_text(manifest)
    (root / "src" / "main.rs").write_text(source)


def test_cargo_toolchain():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(tmp, "my-lib", "pub fn answer() -> i32 { 42 }", 'toolchain = "cargo"\n')
        res = run(["build"], cwd=tmp)
        assert res.returncode != 0 and "local Cargo.toml" in res.stderr
        (tmp / "Cargo.toml").write_text('[package]\nname = "my-lib"\nversion = "0.1.0"\n')
        # Check forwarding without requiring a Rust installation in the test suite.
        cargo = tmp / "cargo"
        cargo.write_text('#!/bin/sh\nprintf "%s\\n" "$@"\nexit "${EXIT_STATUS:-0}"\n')
        cargo.chmod(0o755)
        env = dict(os.environ, PATH=str(tmp) + os.pathsep + os.environ["PATH"])
        common = ["--manifest-path", "Cargo.toml", "--package", "my-lib",
                  "--target-dir", str(tmp.resolve() / "target")]
        for cmd in ("build", "check", "test"):
            res = run([cmd, "--release", "--lib", "--features", "a,b"], cwd=tmp / "src", env=env)
            assert res.returncode == 0, res.stderr
            assert res.stdout.splitlines() == [cmd, *common, "--release", "--lib", "--features", "a,b"]
        assert not (tmp / "cfpkg.lock").exists()
        triple = "riscv32imac-unknown-none-elf"
        for cmd in ("build", "check"):
            res = run([cmd, "--target", triple, "--release"], cwd=tmp, env=env)
            assert res.returncode == 0, res.stderr
            assert res.stdout.splitlines() == [cmd, *common, "--target", triple, "--release"]
        res = run(["test", "--target", triple], cwd=tmp, env=env)
        assert res.returncode != 0 and not res.stdout
        res = run(["test", "--target", triple, "--no-run"], cwd=tmp, env=env)
        assert res.stdout.splitlines() == ["test", *common, "--target", triple, "--no-run"]
        res = run(["test"], cwd=tmp, env=dict(env, EXIT_STATUS="17"))
        assert res.returncode == 17 and res.stdout.splitlines() == ["test", *common]
        res = run(["build", "--cfabric", str(CFABRIC)], cwd=tmp, env=env)
        assert res.returncode == 0 and (tmp / "target/host/dev/lib/libmy-lib.o").is_file()
        write_lib(tmp, "my-lib", "", 'toolchain = "unknown"\n')
        res = run(["build"], cwd=tmp, env=env)
        assert res.returncode != 0 and "package.toolchain" in res.stderr


def test_make_toolchain():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "src").mkdir()
        (tmp / "src/main.c").write_text("int main(void) { return 0; }\n")
        (tmp / "src/api.c").write_text("int answer(void) { return 42; }\n")
        (tmp / "cfabric.toml").write_text(
            '[package]\nname = "cfabric"\nversion = "1.6.0"\n'
            'language = "c"\nkind = "bin"\ntoolchain = "make"\n\n'
            '[[bin]]\nname = "cfabric"\npath = "src/main.c"\n\n'
            '[lib]\nname = "cfabric"\npath = "src/api.c"\n'
        )
        (tmp / "Makefile").write_text(
            "all:\n"
            "\t@printf 'built\\n'\n"
            "clean:\n"
            "\t@printf 'cleaned\\n'\n"
        )
        bin_dir = tmp / "bin"
        bin_dir.mkdir()
        make = bin_dir / "make"
        make.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >> "$MAKE_CALLS"\n')
        make.chmod(0o755)
        cfabric = tmp / "cfabric"
        cfabric.write_text('#!/bin/sh\nprintf "run:%s\\n" "$*"\n')
        cfabric.chmod(0o755)
        calls = tmp / "make-calls"
        env = dict(os.environ, PATH=str(bin_dir) + os.pathsep + os.environ["PATH"],
                   MAKE_CALLS=str(calls))

        res = run(["build"], cwd=tmp, env=env)
        assert res.returncode == 0 and "Using Make for cfabric" in res.stderr
        res = run(["run", "--", "--version"], cwd=tmp, env=env)
        assert res.returncode == 0 and res.stdout == "run:--version\n"
        res = run(["clean"], cwd=tmp, env=env)
        assert res.returncode == 0
        assert calls.read_text().splitlines() == ["all", "all", "clean"]
        assert not (tmp / "cfpkg.lock").exists()

        with (tmp / "cfabric.toml").open("a") as manifest:
            manifest.write('\n[[bin]]\nname = "cfdoc"\npath = "src/doc.c"\n')
        (tmp / "src/doc.c").write_text("int main(void) { return 0; }\n")
        doc = tmp / "cfdoc"
        doc.write_text('#!/bin/sh\nprintf "doc:%s\\n" "$*"\n')
        doc.chmod(0o755)
        assert run(["build", "--bin", "cfdoc"], cwd=tmp, env=env).returncode == 0
        res = run(["run", "--bin", "cfdoc", "--", "--help"], cwd=tmp, env=env)
        assert res.returncode == 0 and res.stdout == "doc:--help\n", res
        res = run(["run", "--", "--version"], cwd=tmp, env=env)
        assert res.returncode == 0 and res.stdout == "run:--version\n", res
        res = run(["build", "--bin", "clean"], cwd=tmp, env=env)
        assert res.returncode == 2 and "unknown binary target" in res.stderr
        assert calls.read_text().splitlines()[3:] == ["cfdoc", "cfdoc", "all"]

        for args in (["build", "--release"], ["build", "--lib"], ["check"], ["test"]):
            res = run(args, cwd=tmp, env=env)
            assert res.returncode == 2 and "only supports build and run" in res.stderr

        (tmp / "Makefile").unlink()
        res = run(["build"], cwd=tmp, env=env)
        assert res.returncode != 0 and "requires a local Makefile" in res.stderr


def test_external_toolchains():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        bin_dir = tmp / "bin"
        bin_dir.mkdir()
        calls = tmp / "calls"
        env = dict(os.environ, PATH=str(bin_dir) + os.pathsep + os.environ["PATH"],
                   CALLS=str(calls))

        def package(name, toolchain, marker):
            root = tmp / name
            (root / "src").mkdir(parents=True)
            (root / "src/main.c").write_text("int main(void) { return 0; }\n")
            (root / "cfabric.toml").write_text(
                f'[package]\nname = "app"\nversion = "0.1.0"\n'
                f'language = "c"\nkind = "bin"\ntoolchain = "{toolchain}"\n'
                '[[bin]]\nname = "app"\npath = "src/main.c"\n'
            )
            (root / marker).write_text("")
            return root

        def tool(name, body):
            path = bin_dir / name
            path.write_text('#!/bin/sh\n' + body)
            path.chmod(0o755)

        configure = package("configure", "configure", "configure")
        (configure / "configure").write_text('printf "configure\\n" >> "$CALLS"\n')
        (configure / "configure").chmod(0o755)
        tool("make", 'printf "make:%s\\n" "$*" >> "$CALLS"\nprintf "#!/bin/sh\\n" > app\nchmod +x app\n')
        res = run(["build"], cwd=configure, env=env)
        assert res.returncode == 0 and "Using configure for app" in res.stderr
        assert calls.read_text().splitlines() == ["configure", "make:"]

        calls.unlink()
        meson = package("meson", "meson", "meson.build")
        tool("meson", 'printf "meson:%s\\n" "$*" >> "$CALLS"\n'
                     'if [ "$1" = setup ]; then mkdir -p build/cfabric; fi\n'
                     'if [ "$1" = compile ]; then printf "#!/bin/sh\\n" > build/cfabric/app; chmod +x build/cfabric/app; fi\n')
        res = run(["build"], cwd=meson, env=env)
        assert res.returncode == 0 and "Using Meson for app" in res.stderr
        assert calls.read_text().splitlines() == [
            "meson:setup build/cfabric --backend=ninja",
            "meson:compile -C build/cfabric",
        ]

        calls.unlink()
        cmake = package("cmake", "cmake", "CMakeLists.txt")
        tool("cmake", 'printf "cmake:%s\\n" "$*" >> "$CALLS"\n'
                     'if [ "$1" = "--build" ]; then mkdir -p build/cfabric; printf "#!/bin/sh\\n" > build/cfabric/app; chmod +x build/cfabric/app; fi\n')
        res = run(["build"], cwd=cmake, env=env)
        assert res.returncode == 0 and "Using CMake for app" in res.stderr
        assert calls.read_text().splitlines() == [
            "cmake:-S . -B build/cfabric",
            "cmake:--build build/cfabric",
        ]
        res = run(["clean"], cwd=cmake, env=env)
        assert res.returncode == 0 and not (cmake / "build/cfabric").exists()


def test_rust_source_sysroot():
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        lib = root / "rust library"
        env = dict(os.environ, CFABRIC_RUST_SRC=str(lib))
        write_project(root, simple_manifest(),
                      "use std::answer;\nfn main() -> i32 { answer() - 42 }\n")
        result = run(["check"], root, env)
        assert result.returncode and "missing Rust core source" in result.stderr, result
        for name in ("core", "alloc", "std"):
            (lib / name / "src").mkdir(parents=True)
        core = lib / "core/src/lib.rs"
        core.write_text("extern crate self as local;\n"
                        "pub fn r#type() -> i32 { 40 }\n"
                        "pub fn base() -> i32 { local::r#type() }\n")
        (lib / "alloc/src/lib.rs").write_text(
            "pub fn bump() -> i32 { core::base() + 1 }\n")
        (lib / "std/src/lib.rs").write_text(
            "pub fn answer() -> i32 { alloc::bump() + 1 }\n")
        result = run(["run"], root, env)
        assert result.returncode == 0, result
        core.write_text('pub fn base() -> i32 { format_args!("{}", 42) }')
        write_project(root, simple_manifest(),
                      "mod focus { fn value() -> i32 { 42 } } fn main() {}")
        probe = dict(env, CFABRIC_RUST_PROBE="crate::focus")
        result = run(["check"], root, probe)
        assert result.returncode and "parsed 'crate::focus' only" in result.stderr, result
        result = run(["check"], root, dict(env, CFABRIC_RUST_PROBE="crate::missing"))
        assert result.returncode and "unknown Rust probe module" in result.stderr, result
        result = run(["check"], root, env)
        assert result.returncode and "format_args!" in result.stderr, result
        write_project(root, simple_manifest(),
                      "use std::answer;\nfn main() -> i32 { answer() - 42 }\n")
        core.write_text("pub fn base() -> i32 { 41 }\n")
        result = run(["run"], root, env)
        assert result.returncode == 1 and "Compiling" in result.stderr, result

        core.write_text("#[prelude_import] use prelude::*; pub mod prelude { pub fn implicit() -> i32 { 40 } }")
        (lib / "alloc/src/lib.rs").write_text("")
        std = lib / "std/src/lib.rs"
        std.write_text("#[prelude_import] use prelude::*; pub mod prelude { pub fn implicit() -> i32 { 42 } }")
        for attrs, expected in (("", 42), ("#![no_std]", 40)):
            write_project(root, simple_manifest(), attrs + """
                mod nested { pub fn read() -> i32 { implicit() } }
                fn main() -> i32 { implicit() + nested::read() - """ + str(2 * expected) + " }")
            result = run(["run"], root, env)
            assert result.returncode == 0, result
        write_project(root, simple_manifest(), "#![no_implicit_prelude] fn main() -> i32 { implicit() }")
        result = run(["check"], root, env)
        assert result.returncode and "implicit" in result.stderr, result


def test_rust_macro_crate_origin():
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        lib = root / "library"
        for name in ("core", "alloc"):
            (lib / name / "src").mkdir(parents=True)
        (lib / "core/src/lib.rs").write_text("pub mod defs; pub fn base() -> i32 { 42 }")
        (lib / "core/src/defs.rs").write_text("""
            #[macro_export]
            macro_rules! value { () => { $crate::defs::helper!() } }
            #[macro_export]
            macro_rules! helper { () => { $crate::base() } }
            pub use helper;
            pub use value;
        """)
        (lib / "alloc/src/lib.rs").write_text("""
            macro_rules! helper { () => { 1 } }
            use core::defs::value;
            pub fn base() -> i32 { 1 }
            pub fn answer() -> i32 { value!() }
        """)
        write_project(root, simple_manifest(),
                      "use alloc::answer; fn main() -> i32 { answer() - 42 }")
        result = run(["run"], root, dict(os.environ, CFABRIC_RUST_SRC=str(lib)))
        assert result.returncode == 0, result


def test_large_dependency_feature_table():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        features = "".join(f"tick_{i} = []\n" for i in range(200))
        write_lib(tmp / "timer", "timer",
                  '#[cfg(feature = "tick_199")] pub fn rate() -> i32 { 199 }\n',
                  deps="\n[features]\n" + features)
        write_app(tmp / "app", "app",
                  'fn main() -> i32 { println!("{}", timer::rate()); 0 }\n',
                  deps='\n[dependencies]\ntimer = { path = "../timer", features = ["tick_199"] }\n')
        res = run(["run"], cwd=tmp / "app")
        assert res.returncode == 0, res.stderr
        assert res.stdout == "199\n", res.stdout


def test_scoped_dependency_aliases():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        for i in (1, 2):
            base = tmp / f"base{i}"
            write_lib(base, f"base{i}", f"pub fn val() -> i32 {{ {i} }}\n")
            write_lib(tmp / f"util{i}", f"util{i}",
                      "use base::val; pub fn get() -> i32 { val() }\n",
                      deps=f'\n[dependencies]\nbase = {{ package = "base{i}", path = "../base{i}" }}\n')
        write_app(tmp / "app", "app",
                  'fn main() -> i32 { println!("{}", util1::get()*10 + util2::get()); 0 }\n',
                  deps='\n[dependencies]\nutil1 = { path = "../util1" }\nutil2 = { path = "../util2" }\n')
        for _ in range(2):
            res = run(["run"], cwd=tmp / "app")
            assert res.returncode == 0, res.stderr
            assert res.stdout == "12\n", res.stdout


def test_multiple_dependency_versions():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        for i in (1, 2):
            base = tmp / f"base{i}"
            write_lib(base, "base", f"pub fn val() -> i32 {{ {i} }}\n")
            manifest = base / "cfabric.toml"
            manifest.write_text(manifest.read_text().replace("0.1.0", f"{i}.0.0"))
            write_lib(tmp / f"util{i}", f"util{i}",
                      "use base::val; pub fn get() -> i32 { val() }\n",
                      deps=f'\n[dependencies]\nbase = {{ path = "../base{i}" }}\n')
        write_app(tmp / "app", "app",
                  'fn main() -> i32 { println!("{}", util1::get()*10 + util2::get()); 0 }\n',
                  deps='\n[dependencies]\nutil1 = { path = "../util1" }\nutil2 = { path = "../util2" }\n')
        for _ in range(2):
            res = run(["run"], cwd=tmp / "app")
            assert res.returncode == 0, res.stderr
            assert res.stdout == "12\n", res.stdout


def test_path_dependencies_and_crate_namespaces():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        base = tmp / "base"
        util = tmp / "util"
        app = tmp / "app"
        write_lib(
            base,
            "base",
            """
pub fn shared() -> i32 { 2 }
pub mod inner {
    pub fn val() -> i32 { 3 }
}
fn secret() -> i32 { 99 }
""",
        )
        write_lib(
            util,
            "util",
            """
use base::inner::val;
pub fn shared() -> i32 { 7 }
pub fn combine(x: i32) -> i32 { x + val() + base::shared() + self::shared() }
""",
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        write_app(
            app,
            "app",
            """
use util::combine;
use util::shared as util_shared;
fn main() -> i32 {
    println!("{}", combine(10) + base::shared() + util_shared());
    0
}
""",
            deps='\n[dependencies]\nutil = { path = "../util" }\nbase = { path = "../base" }\n',
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "31\n", repr(res.stdout)
        graph = app / "target" / "cfg" / "rust-crates.txt"
        assert graph.is_file()
        graph_text = graph.read_text()
        assert "root app" in graph_text
        assert "dep util base" in graph_text
        assert "dep app util" in graph_text

        # Build both a leaf library and one with a transitive crate graph.
        res = run(["build"], cwd=base)
        assert res.returncode == 0, res.stderr
        assert (base / "target/host/dev/lib/libbase.o").is_file()
        res = run(["build", "--release"], cwd=util)
        assert res.returncode == 0, res.stderr
        assert (util / "target/host/release/lib/libutil.o").is_file()

        # Cross-crate privacy.
        write_app(
            app,
            "app",
            "use base::secret;\nfn main() -> i32 { println!(\"{}\", secret()); 0 }\n",
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "private" in res.stderr, res.stderr

        # Transitive crates are not directly importable.
        write_app(
            app,
            "app",
            "use base::shared;\nfn main() -> i32 { println!(\"{}\", shared()); 0 }\n",
            deps='\n[dependencies]\nutil = { path = "../util" }\n',
        )
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "not a dependency" in res.stderr, res.stderr

        # Invalid dependency path.
        write_app(
            app,
            "app",
            "fn main() -> i32 { 0 }\n",
            deps='\n[dependencies]\nbase = { path = "../missing" }\n',
        )
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "is not a directory" in res.stderr, res.stderr

        # Dependency cycles are diagnosed.
        write_lib(base, "base", "pub fn shared() -> i32 { 2 }\n",
                  deps='\n[dependencies]\nutil = { path = "../util" }\n')
        write_app(app, "app", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\nutil = { path = "../util" }\n')
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "cycle" in res.stderr, res.stderr


def feature_manifest(name, features, extra=""):
    return (
        "[package]\n"
        f'name = "{name}"\n'
        'version = "0.1.0"\n'
        'language = "rust"\n'
        'kind = "bin"\n'
        + extra
        + features
    )


def test_feature_query():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        manifest = feature_manifest("demo", """
[features]
default = ["fast"]
fast = { requires = ["core"], description = 'A "fast" mode', category = "speed" }
core = []
small = { conflicts = ["core"] }
""")
        write_project(tmp, manifest)
        for language in ("rust", "python", "swift"):
            (tmp / "cfabric.toml").write_text(manifest.replace('"rust"', f'"{language}"'))
            res = run(["features", "--json"], cwd=tmp)
            assert res.returncode == 0, res.stderr
            data = json.loads(res.stdout)
            assert data["total"] == 3 and data["enabled_count"] == 2
            fast, core, small = data["features"]
            assert fast["requires"] == ["core"] and fast["category"] == "speed"
            assert fast["description"] == 'A "fast" mode'
            assert core["dependents"] == ["fast"] and core["default"]
            assert not small["enabled"] and small["conflicts"] == ["core"]
            assert run(["features", "-nf", "small", "-q"], cwd=tmp).stdout == "small\n"
            res = run(["features", "-f", "small"], cwd=tmp)
            assert res.returncode and "conflicts with" in res.stderr, res.stderr
        write_project(tmp, manifest, source="""
#[cfg(feature = "core")]
fn main() -> i32 { 0 }
""")
        res = run(["build", "-nf", "fast"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        res = run(["build", "--all-features"], cwd=tmp)
        assert res.returncode and "conflicts with" in res.stderr, res.stderr


def test_check_features():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        manifest = feature_manifest(
            "demo",
            "[features]\n"
            "default = [\"ffi\"]\n"
            "ffi = []\n"
            "extra = [\"ffi\"]\n",
        )
        source = """
#[cfg(feature = "ffi")]
const BASE: i32 = 100;
#[cfg(not(feature = "ffi"))]
const BASE: i32 = 200;
#[cfg(feature = "extra")]
fn extra() -> i32 { 7 }
#[cfg(not(feature = "extra"))]
fn extra() -> i32 { 0 }
fn main() -> i32 {
    println!("{}", BASE + extra());
    0
}
"""
        write_project(tmp, manifest, source=source)
        res = run(["run"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "100\n", res.stdout

        res = run(["run", "--no-default-features"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "200\n", res.stdout

        for flags in (["-nf", "extra"], ["-n", "-f", "extra"]):
            res = run(["run", *flags], cwd=tmp)
            assert res.returncode == 0 and res.stdout == "107\n", res.stderr

        res = run(["run", "--no-default-features", "--features", "extra"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "107\n", res.stdout

        res = run(["build", "--all-features"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        res = run(["run", "--features=missing"], cwd=tmp)
        assert res.returncode != 0
        assert "unknown feature 'missing'" in res.stderr

        # check type-checks without emitting an artifact.
        (tmp / "target" / "host" / "dev" / "bin" / "demo").unlink(missing_ok=True)
        res = run(["check"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Checking demo v0.1.0 (dev)" in res.stderr
        assert not (tmp / "target" / "host" / "dev" / "bin" / "demo").exists()

        write_project(tmp, manifest, source="fn main() -> i32 { missing + 1 }\n")
        res = run(["check"], cwd=tmp)
        assert res.returncode != 0
        assert "undefined" in res.stderr, res.stderr


def test_frontend_check_driver_options():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_project(
            root,
            simple_manifest("demo"),
            source="fn main() -> i32 {\n    let bad: i32 = true;\n    0\n}\n",
        )
        res = run(["check", "--diag-format=jsonl", "--stop-after=check"], cwd=root)
        assert res.returncode != 0, res.stderr
        records = []
        for line in res.stderr.splitlines():
            if line.startswith("{"):
                records.append(json.loads(line))
        assert any(
            rec.get("severity") == "error"
            and rec.get("language") == "rust"
            and rec.get("phase") == "check"
            and rec.get("symbol") == "main"
            for rec in records
        ), records
        assert not (root / "target/host/dev/bin/demo").exists()
        res = run(["check", "--diag-format=jsonl", "--symbol", "no_such_symbol"], cwd=root)
        assert res.returncode == 0, res.stderr

        cpp = root / "cpp"
        (cpp / "src").mkdir(parents=True)
        (cpp / "cfabric.toml").write_text(
            '[package]\nname = "cppdemo"\nversion = "0.1.0"\nlanguage = "cpp"\n'
            '[[bin]]\nname = "cppdemo"\npath = "src/main.cpp"\n'
        )
        (cpp / "src/main.cpp").write_text("int main() { return missing_name; }\n")
        res = run(["check", "--diag-format=jsonl"], cwd=cpp)
        assert res.returncode != 0, res.stderr
        cpp_records = [json.loads(line) for line in res.stderr.splitlines()
                       if line.startswith("{")]
        assert any(rec.get("language") == "cpp" and
                   rec.get("severity") == "error" for rec in cpp_records), cpp_records
        assert not (cpp / "target").exists()

        info = subprocess.run([str(CFABRIC), "--frontend-info"],
                              capture_output=True, text=True, cwd=root)
        assert info.returncode == 0, info.stderr
        frontends = {json.loads(line)["frontend"]: json.loads(line)["stages"]
                     for line in info.stdout.splitlines() if line.strip()}
        assert "check" in frontends["rust"]
        assert "parse" in frontends["cpp"] and "check" in frontends["cpp"]


def test_frontend_loop_tool_and_diagnostics():
    tool = ROOT / "tools" / "frontend_loop.py"
    assert tool.is_file(), tool
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        bad = root / "bad.rs"
        bad.write_text(
            "fn one() { let x: i32 = true; }\n"
            "fn two() { let y: bool = 1; }\n"
            "fn main() -> i32 { 0 }\n")
        artifacts = root / "artifacts"
        res = subprocess.run(
            [sys.executable, str(tool), "diagnose", str(bad), "--lang", "rust",
             "--max-errors=3", "--artifacts-dir", str(artifacts)],
            capture_output=True, text=True)
        assert res.returncode != 0, res.stderr
        assert "unique diagnostics: 2" in res.stdout, res.stdout
        assert "mismatched types: expected i32, found bool" in res.stdout, res.stdout
        assert (artifacts / "command.txt").is_file()
        assert "--stop-after=check" in (artifacts / "command.txt").read_text()
        assert (artifacts / "output.log").is_file()
        assert (artifacts / "diagnostics.jsonl").is_file()
        diag_records = [json.loads(line) for line in
                        (artifacts / "diagnostics.jsonl").read_text().splitlines()
                        if line.strip()]
        assert {rec["symbol"] for rec in diag_records} == {"one", "two"}, diag_records

        # Lower-stage attribution uses the failing function's real module path,
        # symbol and phase instead of the root file's stale context.
        modroot = root / "lowerctx"
        modroot.mkdir()
        (modroot / "main.rs").write_text(
            "mod b;\nfn main() -> i32 { b::wrong_array([0, 0]); 0 }\n")
        (modroot / "b.rs").write_text(
            "pub fn take4(_x: [u8; 4]) {}\n"
            "pub fn wrong_array(x: [u8; 2]) { take4(x); }\n")
        attrs = root / "lower-artifacts"
        res = subprocess.run(
            [sys.executable, str(tool), "diagnose",
             "--project-dir", str(modroot), "main.rs", "--lang", "rust",
             "--stage", "lower", "--no-recover-check", "--artifacts-dir", str(attrs)],
            capture_output=True, text=True)
        assert res.returncode != 0, res.stderr
        recs = [json.loads(line) for line in
                (attrs / "diagnostics.jsonl").read_text().splitlines()
                if line.strip()]
        assert len(recs) == 1, recs
        rec = recs[0]
        assert rec["phase"] == "lower", rec
        assert Path(rec["path"]).name == "b.rs", rec
        assert "wrong_array" in rec["symbol"], rec
        assert "incompatible aggregate types" in rec["message"], rec
        assert "b.rs" in res.stdout, res.stdout

        # Repro/compile produce a focused single-file command and artifact.
        compile_art = root / "compile-art"
        obj = root / "bad.o"
        res = subprocess.run(
            [sys.executable, str(tool), "repro", str(bad), "--lang", "rust",
             "--mode", "compile", "--output", str(obj)],
            capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        assert "-c -o" in res.stdout and str(bad) in res.stdout, res.stdout
        res = subprocess.run(
            [sys.executable, str(tool), "compile",
             "--project-dir", str(root), str(bad), "--lang", "rust",
             "--output", str(obj), "--artifacts-dir", str(compile_art)],
            capture_output=True, text=True)
        assert res.returncode != 0, res.stderr
        assert (compile_art / "compile-command.txt").is_file()
        assert (compile_art / "diagnostics.jsonl").is_file()

        # Generic fixture runner handles check/lower/run fixtures.
        fixture_dir = ROOT / "tests/frontends/fixtures"
        res = subprocess.run(
            [sys.executable, str(tool), "fixture", "run",
             str(fixture_dir / "rust/lower_context/case.toml"),
             str(fixture_dir / "rust/exitcode_run.toml"),
             str(fixture_dir / "c/check_ok.toml")],
            capture_output=True, text=True)
        assert res.returncode == 0, res.stdout + res.stderr
        assert "3 passed, 0 failed" in res.stdout, res.stdout

        # Generic reducer preserves the requested diagnostic signature.
        reduced = root / "bad.reduced.rs"
        res = subprocess.run(
            [sys.executable, str(tool), "reduce", str(bad), "--lang", "rust",
             "--mode", "check", "--signature", "mismatched types: expected i32",
             "--output", str(reduced), "--time-budget", "10"],
            capture_output=True, text=True)
        assert res.returncode == 0, res.stdout + res.stderr
        assert reduced.is_file(), res.stdout
        assert len(reduced.read_text().splitlines()) < len(bad.read_text().splitlines())

        # cfpkg command tracing and failure diagnostics expose the exact
        # reproducible cfabric invocation for each build command.
        proj = root / "traceproj"
        proj.mkdir()
        (proj / "cfpkg.toml").write_text(
            '[package]\nname = "traceproj"\nversion = "0.1.0"\n'
            'language = "rust"\nkind = "bin"\n')
        (proj / "src").mkdir()
        (proj / "src/main.rs").write_text(
            "fn main() -> i32 { let x: i32 = true; 0 }\n")
        env = dict(os.environ, CFPKG_TRACE_COMMANDS="1",
                   CFPKG_HOME=str(ROOT / "build" / "cfpkg-home"))
        res = subprocess.run([str(CFPKG), "build"], cwd=proj,
                             capture_output=True, text=True, env=env)
        assert res.returncode != 0, res.stdout + res.stderr
        assert "cfpkg: exec:" in res.stderr, res.stderr
        assert "cfpkg: failing command" in res.stderr, res.stderr
        assert str(CFABRIC) in res.stderr, res.stderr


def test_frontend_loop_focused_crate_graph():
    tool = ROOT / "tools" / "frontend_loop.py"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        base = tmp / "base"
        app = tmp / "app"
        write_lib(base, "base", "pub fn value() -> i32 { 41 }\n")
        write_app(
            app, "app",
            'fn main() -> i32 { println!("{}", base::value()); 0 }\n',
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        env = dict(os.environ, CFPKG_HOME=str(tmp / "cfpkg-home"),
                   CFPKG_OFFLINE="1")
        res = run(["check"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        graph = app / "target" / "cfg" / "rust-crates.txt"
        assert graph.is_file(), graph
        original = graph.read_text()
        assert "crate base " in original and "crate app " in original

        # Add an unrelated crate whose source cannot be parsed. A focused
        # --unit compile must prune it from the graph instead of loading it.
        unrelated = tmp / "unrelated.rs"
        unrelated.write_text("this is not valid rust !!!\n")
        with graph.open("a") as fh:
            fh.write(f"crate unrelated {unrelated}\n")
            fh.write("dep app unrelated\n")

        obj = tmp / "base.o"
        artifacts = tmp / "artifacts"
        res = subprocess.run(
            [sys.executable, str(tool), "compile",
             "--project-dir", str(app), "--unit", "base",
             "--output", str(obj), "--artifacts-dir", str(artifacts)],
            capture_output=True, text=True, env=env)
        assert res.returncode == 0, res.stdout + res.stderr
        assert obj.is_file()
        focused = app / "target" / "frontend-loop" / "graphs" / "base.graph"
        assert focused.is_file(), focused
        focused_text = focused.read_text()
        assert "root base\n" in focused_text
        assert "lower base\n" in focused_text
        assert "crate base " in focused_text
        assert "unrelated" not in focused_text
        assert "crate app " not in focused_text
        command = (artifacts / "compile-command.txt").read_text()
        assert str(focused) in command and str(graph) not in command, command

        # Parsing the original graph still reaches the invalid unrelated crate.
        parse = subprocess.run(
            [str(CFABRIC), "--stop-after=parse", "--diag-format=jsonl",
             "--crate-graph", str(graph), str(base / "src" / "lib.rs")],
            capture_output=True, text=True)
        assert parse.returncode != 0, parse.stdout + parse.stderr
        # With an explicit lower crate the Rust frontend prunes the graph scan
        # to that crate's dependency closure, so the unrelated bad crate is not
        # even read or macro-expanded.
        lowered = tmp / "lowered.txt"
        lines = graph.read_text().splitlines()
        lines.insert(1, "lower base")
        lines = [ln for ln in lines if not ln.startswith("status ")]
        lowered.write_text("\n".join(lines) + "\n")
        focused_parse = subprocess.run(
            [str(CFABRIC), "--stop-after=parse", "--diag-format=jsonl",
             "--crate-graph", str(lowered), str(base / "src" / "lib.rs")],
            capture_output=True, text=True)
        assert focused_parse.returncode == 0, focused_parse.stdout + focused_parse.stderr


def test_dev_check_reuses_but_does_not_write_check_cache():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        home = tmp / "cfpkg-home"
        env = dict(os.environ, CFPKG_HOME=str(home), CFPKG_OFFLINE="1",
                   CFPKG_ASSUME_DEPS_CHECKED="0")
        env.pop("CFPKG_NO_CACHE", None)
        write_lib(tmp / "base", "base", "pub fn value() -> i32 { 10 }\n")
        app = tmp / "app"
        write_app(
            app, "app",
            'fn main() -> i32 { println!("{}", base::value()); 0 }\n',
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        res = run(["check"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        check_dir = home / "cache" / "checks"
        ok_files = sorted(check_dir.glob("*.ok"))
        assert len(ok_files) == 1, ok_files
        graph = app / "target" / "cfg" / "rust-crates.txt"

        # A development/filter check reuses the cached dependency check.
        res = run(["check", "--unit", "app", "--stop-after=check"],
                  cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        text = graph.read_text()
        assert "trusted base\n" in text, text
        assert len(list(check_dir.glob("*.ok"))) == 1

        # Targeting the dependency explicitly prevents trusting it.
        res = run(["check", "--unit", "base", "--diag-format=jsonl"],
                  cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        text = graph.read_text()
        assert "trusted base\n" not in text, text
        assert len(list(check_dir.glob("*.ok"))) == 1

        # Development checks never write new cache entries.
        for path in list(check_dir.glob("*.ok")):
            path.unlink()
        res = run(["check", "--unit", "app", "--stop-after=check"],
                  cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert not list(check_dir.glob("*.ok"))
        assert "trusted base\n" not in graph.read_text()


def test_split_failure_retry_policy_and_failed_object_cache():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        dep = tmp / "dep"
        app = tmp / "app"
        write_lib(dep, "dep", "pub fn broken() -> i32 { \"bad\" }\n")
        write_app(
            app, "app",
            "fn main() -> i32 { println!(\"{}\", dep::broken()); 0 }\n",
            deps='\n[dependencies]\ndep = { path = "../dep" }\n',
        )
        env = dict(os.environ, CFPKG_HOME=str(tmp / "cfpkg-home"),
                   CFPKG_OFFLINE="1", CFPKG_TRACE_COMMANDS="1")
        env.pop("CFPKG_NO_CACHE", None)
        res = run(["build"], cwd=app, env=env)
        assert res.returncode != 0, res.stdout + res.stderr
        assert ("mismatched types" in res.stderr or "expected i32" in res.stderr or
                "incompatible aggregate types" in res.stderr), res.stderr
        # A deterministic frontend error must not retry the crate in 2/4/8 objects.
        assert "retrying crate" not in res.stderr, res.stderr
        exec_lines = [ln for ln in res.stderr.splitlines()
                      if ln.startswith("cfpkg: exec:")]
        assert len(exec_lines) == 1, res.stderr
        fail_file = app / "target/cfg/objects/host/dev/dep.o.fail"
        assert fail_file.is_file(), list((app / "target/cfg/objects/host/dev").glob("*"))

        # The unchanged failed object is replayed from the failure cache
        # instead of invoking cfabric again.
        res = run(["build"], cwd=app, env=env)
        assert res.returncode != 0, res.stdout + res.stderr
        assert "reusing cached failure for 'dep'" in res.stderr, res.stderr
        assert ("expected i32" in res.stderr or
                "incompatible aggregate types" in res.stderr), res.stderr
        assert not any(ln.startswith("cfpkg: exec:") for ln in res.stderr.splitlines()), res.stderr

        # Fixing the source changes the object key and succeeds.
        (dep / "src" / "lib.rs").write_text("pub fn broken() -> i32 { 7 }\n")
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n", res.stdout

    check_capacity_retries(batch=False)
    if os.name != "nt":
        check_capacity_retries(batch=True)


def check_capacity_retries(batch):
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        dep = tmp / "dep"
        app = tmp / "app"
        write_lib(dep, "dep", "pub fn value() -> i32 { 1 }\n")
        write_app(
            app, "app",
            "fn main() -> i32 { println!(\"{}\", dep::value()); 0 }\n",
            deps='\n[dependencies]\ndep = { path = "../dep" }\n',
        )
        log = tmp / "calls.log"
        fake = tmp / "fake-cfabric"
        fake.write_text(
            "#!/bin/sh\n"
            "part=whole\n"
            "outputs=0\n"
            "for arg do case $arg in\n"
            "  --rust-part=*) part=${arg#*=} ;;\n"
            "  --rust-part-out) outputs=$((outputs + 1)) ;;\n"
            "esac; done\n"
            "if [ $outputs -gt 0 ]; then part=batch/$outputs; fi\n"
            f"echo $part >> '{log}'\n"
            "echo 'rust: netlist node limit exceeded' >&2\n"
            "exit 1\n"
        )
        fake.chmod(fake.stat().st_mode | 0o111)
        env = dict(os.environ, CFPKG_HOME=str(tmp / "cfpkg-home"),
                   CFPKG_OFFLINE="1", CFABRIC=str(fake), CFPKG_RUST_BATCH="1" if batch else "0")
        env.pop("CFPKG_NO_CACHE", None)
        res = run(["build"], cwd=app, env=env)
        assert res.returncode != 0, res.stdout + res.stderr
        # Capacity retries double the split up to 32. Parallel workers
        # can finish in any order, but each part should run exactly once.
        calls = log.read_text().splitlines()
        expected = ["whole"]
        for parts in (2, 4, 8, 16, 32):
            assert res.stderr.count(f"retrying crate 'dep' in {parts} objects") == 1, res.stderr
            if batch:
                expected.append(f"batch/{parts}")
                continue
            count = 1 if os.name == "nt" else parts
            expected.extend(f"{part}/{parts}" for part in range(count))
        assert sorted(calls) == sorted(expected), calls


def test_frontend_loop_result_cache():
    tool = ROOT / "tools" / "frontend_loop.py"
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        src = root / "main.rs"
        src.write_text("fn main() -> i32 { 0 }\n")
        obj = root / "main.o"
        cache_root = root / "target" / "frontend-loop" / "cache"
        cmd = [sys.executable, str(tool), "compile", "--project-dir", str(root),
               str(src), "--lang", "rust", "--output", str(obj)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        assert res.returncode == 0, res.stdout + res.stderr
        assert obj.is_file()
        assert "cache: hit" not in res.stderr, res.stderr
        entries = list(cache_root.iterdir())
        assert len(entries) == 1, entries
        obj.unlink()
        res = subprocess.run(cmd, capture_output=True, text=True)
        assert res.returncode == 0, res.stdout + res.stderr
        assert "cache: hit" in res.stderr, res.stderr
        assert obj.is_file()
        # Editing the source invalidates the cached result and recompiles.
        src.write_text("fn helper() -> i32 { 7 }\nfn main() -> i32 { helper() }\n")
        res = subprocess.run(cmd, capture_output=True, text=True)
        assert res.returncode == 0, res.stdout + res.stderr
        assert "cache: hit" not in res.stderr, res.stderr
        assert len(list(cache_root.iterdir())) == 2
        # Failed results are cached and replay the same diagnostics.
        bad = root / "bad.rs"
        bad.write_text("fn main() -> i32 { let x: i32 = true; 0 }\n")
        bad_obj = root / "bad.o"
        bad_cmd = [sys.executable, str(tool), "compile", "--project-dir", str(root),
                   str(bad), "--lang", "rust", "--output", str(bad_obj)]
        res = subprocess.run(bad_cmd, capture_output=True, text=True)
        assert res.returncode != 0
        res2 = subprocess.run(bad_cmd, capture_output=True, text=True)
        assert res2.returncode != 0
        assert "cache: hit" in res2.stderr, res2.stderr
        assert "mismatched types: expected i32, found bool" in res2.stdout, res2.stdout


def test_check_failure_and_dev_success_result_cache():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_app(app, "app", "fn main() -> i32 { let x: i32 = true; 0 }\n")
        env = dict(os.environ, CFPKG_HOME=str(tmp / "cfpkg-home"),
                   CFPKG_OFFLINE="1", CFPKG_TRACE_COMMANDS="1")
        env.pop("CFPKG_NO_CACHE", None)
        res = run(["check"], cwd=app, env=env)
        assert res.returncode != 0, res.stderr
        res = run(["check"], cwd=app, env=env)
        assert res.returncode != 0, res.stderr
        assert "reusing cached failure for 'app'" in res.stderr, res.stderr
        assert "mismatched types" in res.stderr, res.stderr
        assert not any(line.startswith("cfpkg: exec:") for line in res.stderr.splitlines()), res.stderr
        # Fixing the source changes the cache key and rechecks.
        (app / "src" / "main.rs").write_text("fn main() -> i32 { 0 }\n")
        res = run(["check"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        # Successful development checks are also cached without writing the
        # normal check fingerprint/check cache.
        dev = ["check", "--stop-after=check", "--unit", "app"]
        env2 = dict(env)
        env2.pop("CFPKG_TRACE_COMMANDS", None)
        res = run(dev, cwd=app, env=env2)
        assert res.returncode == 0, res.stderr
        res = run(dev, cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert "reusing cached frontend result for 'app'" in res.stderr, res.stderr
        assert not any(line.startswith("cfpkg: exec:") for line in res.stderr.splitlines()), res.stderr
        (app / "src" / "main.rs").write_text("fn main() -> i32 { 1 }\n")
        res = run(dev, cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert any(line.startswith("cfpkg: exec:") for line in res.stderr.splitlines()), res.stderr


def test_parallel_split_object_builds():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        a = tmp / "a"
        b = tmp / "b"
        app = tmp / "app"
        write_lib(a, "a", "pub fn a() -> i32 { 1 }\n")
        write_lib(b, "b", "pub fn b() -> i32 { 2 }\n")
        write_app(
            app, "app",
            'fn main() -> i32 { println!("{}", a::a() + b::b()); 0 }\n',
            deps=('\n[dependencies]\n'
                  'a = { path = "../a" }\n'
                  'b = { path = "../b" }\n'),
        )
        log = tmp / "jobs"
        log.mkdir()
        real = str(CFABRIC)
        wrapper = tmp / "parallel-cfabric"
        wrapper.write_text(
            "#!/usr/bin/env python3\n"
            "import os, sys, time\n"
            "from pathlib import Path\n"
            f"real = {real!r}\n"
            f"log = Path({str(log)!r})\n"
            "args = sys.argv[1:]\n"
            "if '--rust-core' in args:\n"
            "    os.execv(real, [real] + args)\n"
            "graph = ''\n"
            "for i, a in enumerate(args):\n"
            "    if a == '--crate-graph' and i + 1 < len(args):\n"
            "        graph = args[i + 1]\n"
            "name = Path(graph).name\n"
            "if name in ('a.graph', 'b.graph'):\n"
            "    (log / name).write_text('started')\n"
            "    other = log / ('b.graph' if name == 'a.graph' else 'a.graph')\n"
            "    deadline = time.time() + 5\n"
            "    while time.time() < deadline and not other.exists():\n"
            "        time.sleep(0.02)\n"
            "    if not other.exists():\n"
            "        print('dependent crates did not compile concurrently', file=sys.stderr)\n"
            "        sys.exit(3)\n"
            "os.execv(real, [real] + args)\n"
        )
        wrapper.chmod(wrapper.stat().st_mode | 0o111)
        env = dict(os.environ, CFPKG_HOME=str(tmp / "cfpkg-home"),
                   CFPKG_OFFLINE="1", CFABRIC=str(wrapper))
        env.pop("CFPKG_JOBS", None)
        res = run(["build", "-j", "2"], cwd=app, env=env)
        assert res.returncode == 0, res.stdout + res.stderr
        assert (log / "a.graph").is_file() and (log / "b.graph").is_file()


def test_frontend_helper_recovery_filtering_source_trace():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        source = (
            "const BAD: i32 = 1 + true;\n"
            "fn first() { let x: i32 = true; }\n"
            "fn second() { let y: bool = 1; }\n"
            "fn moved() { let s = String::from(\"x\"); let a = s; let b = s; let _ = (a, b); }\n"
            "fn main() -> i32 { 0 }\n"
        )
        write_project(root, simple_manifest("helperdemo"), source)
        # Default checking still aborts on the first semantic error.
        res = run(["check", "--diag-format=jsonl", "--stop-after=check"], cwd=root)
        assert res.returncode != 0, res.stderr
        first_records = [json.loads(line) for line in res.stderr.splitlines()
                         if line.startswith("{")]
        assert len(first_records) == 1, first_records
        # Recovery collects independent top-level function/const errors and
        # respects the diagnostic budget without emitting an extra fatal error.
        res = run(["check", "--recover-check", "--max-errors=2",
                   "--diag-format=jsonl", "--stop-after=check"], cwd=root)
        assert res.returncode != 0, res.stderr
        records2 = [json.loads(line) for line in res.stderr.splitlines()
                    if line.startswith("{")]
        assert len(records2) == 2, records2
        res = run(["check", "--recover-check", "--max-errors=3",
                   "--diag-format=jsonl", "--stop-after=check"], cwd=root)
        assert res.returncode != 0, res.stderr
        records = [json.loads(line) for line in res.stderr.splitlines()
                   if line.startswith("{")]
        symbols = {rec.get("symbol") for rec in records}
        assert len(records) == 3, records
        assert {"BAD", "first", "second"} <= symbols, records
        assert all(rec.get("path") == str(root / "src/main.rs") for rec in records), records
        # Filtered checks skip unrelated check and borrow work.
        res = run(["check", "--diag-format=jsonl", "--symbol=main",
                   "--stop-after=check", "--trace-unit=helperdemo",
                   "--probe-unit=helperdemo"], cwd=root)
        assert res.returncode == 0, res.stderr
        assert "cfabric: trace stage=check-start" in res.stderr, res.stderr
        assert "cfabric: probe stage=check" in res.stderr, res.stderr

        # Multi-file recovery restores each function's real source path.
        modroot = root / "modsrc"
        modroot.mkdir()
        (modroot / "main.rs").write_text(
            "mod a;\nmod b;\nfn main() -> i32 { let _ = a::one(); let _ = b::two(); 0 }\n")
        (modroot / "a.rs").write_text("pub fn one() { let x: i32 = true; }\n")
        (modroot / "b.rs").write_text("pub fn two() { let y: bool = 1; }\n")
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--recover-check", "--max-errors=2",
             "--diag-format=jsonl", str(modroot / "main.rs")],
            capture_output=True, text=True)
        assert res.returncode != 0, res.stderr
        mod_records = [json.loads(line) for line in res.stderr.splitlines()
                       if line.startswith("{")]
        assert len(mod_records) == 2, mod_records
        assert {Path(rec["path"]).name for rec in mod_records} == {"a.rs", "b.rs"}, mod_records
        assert all(rec["line"] == 1 for rec in mod_records), mod_records

        # Macro-expanded diagnostics map back to the original invocation line.
        macro_file = root / "macro_map.rs"
        macro_file.write_text(
            "macro_rules! inner {\n"
            "    () => {\n"
            "        let x: i32 = true;\n"
            "    };\n"
            "}\n"
            "macro_rules! outer {\n"
            "    () => {\n"
            "        inner!();\n"
            "    };\n"
            "}\n"
            "fn main() -> i32 {\n"
            "    outer!();\n"
            "    0\n"
            "}\n")
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--diag-format=jsonl", str(macro_file)],
            capture_output=True, text=True)
        assert res.returncode != 0, res.stderr
        macro_records = [json.loads(line) for line in res.stderr.splitlines()
                         if line.startswith("{")]
        assert len(macro_records) == 1, macro_records
        assert macro_records[0]["line"] == 12, macro_records
        assert macro_records[0]["column"] == 5, macro_records
        assert macro_records[0]["note"] == "in macro expansion", macro_records

        # Symbol filters include lazy dependencies such as closures reachable
        # from a matching root during borrow/fold passes.
        closure_file = root / "filter_closure.rs"
        closure_file.write_text(
            "fn main() -> i32 {\n"
            "    let f = || {\n"
            "        let s = String::from(\"closure\");\n"
            "        let a = s;\n"
            "        let b = s;\n"
            "        let _ = (a, b);\n"
            "    };\n"
            "    f();\n"
            "    0\n"
            "}\n")
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--diag-format=jsonl",
             "--filter-symbol=main", str(closure_file)],
            capture_output=True, text=True)
        assert res.returncode != 0, res.stderr
        closure_records = [json.loads(line) for line in res.stderr.splitlines()
                           if line.startswith("{")]
        assert any("_rs_closure_" in (rec.get("symbol") or "")
                   for rec in closure_records), closure_records

        # Transitive failures suppress dependent cascade errors while keeping
        # independent errors in other top-level items.
        cascade_file = root / "cascade_recover.rs"
        cascade_file.write_text(
            "fn bad() -> i32 { let z: i32 = true; 0 }\n"
            "fn mid() -> i32 { bad() }\n"
            "fn top() -> i32 { mid() }\n"
            "fn independent() { let q: bool = 1; }\n"
            "fn main() -> i32 { top() }\n")
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--recover-check", "--max-errors=5",
             "--diag-format=jsonl", str(cascade_file)],
            capture_output=True, text=True)
        assert res.returncode != 0, res.stderr
        cascade_records = [json.loads(line) for line in res.stderr.splitlines()
                           if line.startswith("{")]
        assert {rec.get("symbol") for rec in cascade_records} == {"bad", "independent"}, cascade_records

        # Trait-impl validation participates in recovery at item boundaries.
        trait_file = root / "trait_recover.rs"
        trait_file.write_text(
            "trait A { fn a(&self); fn b(&self); }\n"
            "struct S;\n"
            "impl A for S { }\n"
            "struct T;\n"
            "impl A for T { }\n"
            "fn main() -> i32 { 0 }\n")
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--recover-check", "--max-errors=2",
             "--diag-format=jsonl", str(trait_file)],
            capture_output=True, text=True)
        assert res.returncode != 0, res.stderr
        trait_records = [json.loads(line) for line in res.stderr.splitlines()
                         if line.startswith("{")]
        assert len(trait_records) == 2, trait_records
        assert {rec.get("symbol") for rec in trait_records} == {"S", "T"}, trait_records
        assert all("missing method" in rec.get("message", "") for rec in trait_records), trait_records

        # Trait-definition supertrait validation also recovers per definition.
        super_file = root / "trait_super_recover.rs"
        super_file.write_text(
            "trait A: MissingOne { }\n"
            "trait B: MissingTwo { }\n"
            "fn main() -> i32 { 0 }\n")
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--recover-check", "--max-errors=2",
             "--diag-format=jsonl", str(super_file)],
            capture_output=True, text=True)
        assert res.returncode != 0, res.stderr
        super_records = [json.loads(line) for line in res.stderr.splitlines()
                         if line.startswith("{")]
        assert {rec.get("symbol") for rec in super_records} == {"A", "B"}, super_records

        # Focused resolution tracing shows method/function lookup decisions.
        resolve_file = root / "resolve_trace.rs"
        resolve_file.write_text(
            "struct Foo;\n"
            "impl Foo { fn bar(&self) -> i32 { 7 } }\n"
            "struct Boxed<T> { value: T }\n"
            "impl<T> Boxed<T> { fn new(v: T) -> Self { Boxed { value: v } } }\n"
            "fn helper() -> i32 { 3 }\n"
            "fn main() -> i32 { let f = Foo; let b = Boxed::new(1); f.bar() + helper() + b.value }\n")
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--trace-resolution", str(resolve_file)],
            capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        assert "cfabric: resolve lang=rust kind=method phase=lookup symbol=bar receiver=Foo decision=start" in res.stderr, res.stderr
        assert "cfabric: resolve lang=rust kind=method phase=dispatch symbol=bar receiver=Foo decision=found" in res.stderr, res.stderr
        assert "cfabric: resolve lang=rust kind=function phase=call symbol=helper" in res.stderr, res.stderr
        assert "cfabric: resolve lang=rust kind=field phase=lookup symbol=value" in res.stderr, res.stderr
        assert "decision=success" in res.stderr, res.stderr
        assert "kind=generic-impl" in res.stderr and "bounds=T" in res.stderr, res.stderr
        assert "candidates=" in res.stderr and "reason=accepted" in res.stderr, res.stderr
        env_filtered = dict(os.environ, CF_TRACE_RESOLUTION_MATCH="no_such_symbol")
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--trace-resolution", str(resolve_file)],
            capture_output=True, text=True, env=env_filtered)
        assert res.returncode == 0, res.stderr
        assert "cfabric: resolve" not in res.stderr, res.stderr

        # Generic trace/probe hooks are opt-in and stage-scoped.
        trace_file = root / "probe_demo.rs"
        trace_file.write_text("fn main() -> i32 { 0 }\n")
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--trace-unit=probe_demo",
             "--probe-unit=probe_demo", str(trace_file)],
            capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        assert "cfabric: trace stage=parse" in res.stderr, res.stderr
        assert "cfabric: trace stage=check-fn-start" in res.stderr, res.stderr
        assert "cfabric: probe stage=check" in res.stderr, res.stderr
        assert "cfabric: probe stage=check-item" in res.stderr, res.stderr

        # C/C++ unit filtering skips nonmatching TUs before frontend analysis.
        cfile = root / "cfilter.c"
        cfile.write_text("int broken(void) { return missing_name; }\n")
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--lang=c", "--filter-file=other.c",
             str(cfile)], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--lang=c", "--filter-file=cfilter.c",
             str(cfile)], capture_output=True, text=True)
        assert res.returncode != 0, res.stderr
        cppfile = root / "cfilter.cpp"
        cppfile.write_text("int broken() { return missing_name; }\n")
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--lang=cpp", "--filter-file=other.cpp",
             str(cppfile)], capture_output=True, text=True)
        assert res.returncode == 0, res.stderr
        res = subprocess.run(
            [str(CFABRIC), "--check-only", "--lang=cpp", "--filter-file=cfilter.cpp",
             str(cppfile)], capture_output=True, text=True)
        assert res.returncode != 0, res.stderr


def test_test_artifact_isolation():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_project(root, simple_manifest("multi",
            '[[bin]]\nname = "one"\npath = "src/one.rs"\n'
            '[[bin]]\nname = "one-test"\npath = "src/two.rs"\n'), None)
        (root / "src/one.rs").write_text(
            'fn main() -> i32 { 0 }\n#[test]\nfn fails() { assert!(false); }\n')
        (root / "src/two.rs").write_text('fn main() -> i32 { println!("two"); 0 }\n')
        for _ in range(2):
            result = run(["test", "--bin", "one"], cwd=root)
            assert result.returncode != 0 and "1 failed" in result.stdout, result
            result = run(["run", "--bin", "one-test"], cwd=root)
            assert result.returncode == 0 and result.stdout.strip() == "two", result


def test_python_test_discovery():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_project(root, simple_manifest().replace('"rust"', '"python"'), None)
        source = root / "src/main.py"
        source.write_text('def test_a():\n    print("A")\ndef test_b():\n    print("B")\n')
        # Serial execution streams output. Parallel workers capture it on success.
        result = run(["test", "-j", "1"], cwd=root)
        assert result.returncode == 0 and "2 passed; 0 failed" in result.stdout, result
        lines = result.stdout.splitlines()
        assert lines.count("A") == lines.count("B") == 1, result
        if os.name != "nt":
            parallel = run(["test", "-j", "2"], cwd=root)
            assert parallel.returncode == 0 and "2 passed; 0 failed" in parallel.stdout, parallel
            assert not {"A", "B"}.intersection(parallel.stdout.splitlines()), parallel
        runner = root / "target/host/dev/tests/demo-test"
        assert subprocess.check_output([runner, "--list"], text=True) == "test_a\ntest_b\n"
        assert subprocess.check_output([runner], text=True) == "A\ntest_a\nB\ntest_b\n"
        assert subprocess.run([runner, "unknown"]).returncode != 0
        source.write_text(source.read_text().replace('print("B")', 'assert False'))
        result = run(["test"], cwd=root)
        assert result.returncode != 0 and "test test_b ... FAILED" in result.stdout, result
        assert "1 passed; 1 failed" in result.stdout, result


def test_large_test_listing():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_project(root, simple_manifest().replace('"rust"', '"python"'), None)
        (root / "src/main.py").write_text("".join(
            f"def test_{i:03d}():\n    assert {i < 256}\n" for i in range(257)))
        result = run(["test"], cwd=root)
        assert result.returncode != 0 and "test test_256 ... FAILED" in result.stdout, result
        assert "256 passed; 1 failed" in result.stdout, result


def test_test_harness():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        manifest = feature_manifest(
            "tests",
            "[features]\n"
            "default = []\n"
            "extra = []\n",
        )
        source = """
fn main() -> i32 { 0 }
#[test]
fn passes() { assert_eq!(2 + 2, 4); }
#[test]
fn fails() { assert_eq!(1, 2); }
#[cfg(feature = "extra")]
#[test]
fn extra_test() { assert!(true); }
#[cfg(not(feature = "extra"))]
#[test]
fn no_extra() { assert!(true); }
"""
        write_project(tmp, manifest, source=source)
        res = run(["test"], cwd=tmp)
        assert res.returncode != 0, "failing test should fail the suite"
        assert "running 3 tests" in res.stdout, res.stdout
        assert "tests::passes ... ok" in res.stdout, res.stdout
        assert "tests::fails ... FAILED" in res.stdout, res.stdout
        assert "tests::no_extra ... ok" in res.stdout, res.stdout
        assert "2 passed; 1 failed" in res.stdout, res.stdout

        listed = run(["test", "--list"], cwd=tmp)
        assert listed.returncode == 0, listed.stderr
        assert listed.stdout.splitlines() == [
            "tests::fails", "tests::no_extra", "tests::passes"], listed.stdout
        assert "running " not in listed.stdout
        assert "test result:" not in listed.stdout

        no_run = run(["test", "--no-run"], cwd=tmp)
        assert no_run.returncode == 0, no_run.stderr
        assert "test tests::passes ... ok" not in no_run.stdout
        assert "test result:" not in no_run.stdout

        listed_no_run = run(["test", "--list", "--no-run"], cwd=tmp)
        assert listed_no_run.returncode == 0, listed_no_run.stderr
        assert "tests::passes" in listed_no_run.stdout

        filtered = run(["test", "passes"], cwd=tmp)
        assert filtered.returncode == 0, filtered.stderr
        assert "running 1 test" in filtered.stdout
        assert "test tests::passes ... ok" in filtered.stdout
        assert "tests::fails" not in filtered.stdout
        assert "test result: ok. 1 passed; 0 failed" in filtered.stdout

        globbed = run(["test", "pass*"], cwd=tmp)
        assert globbed.returncode == 0, globbed.stderr
        assert "running 1 test" in globbed.stdout
        assert "test tests::passes ... ok" in globbed.stdout

        none = run(["test", "does_not_match"], cwd=tmp)
        assert none.returncode == 0, none.stderr
        assert "running 0 tests" in none.stdout
        assert "test result: ok. 0 passed; 0 failed" in none.stdout

        # Remove the failing test and check feature gating of test functions.
        write_project(tmp, manifest, source=source.replace(
            "#[test]\nfn fails() { assert_eq!(1, 2); }\n", ""))
        res = run(["test"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "running 2 tests" in res.stdout
        assert "tests::extra_test" not in res.stdout
        assert "2 passed; 0 failed" in res.stdout

        res = run(["test", "--features", "extra"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "tests::extra_test ... ok" in res.stdout
        assert "tests::no_extra" not in res.stdout

    # Library packages can run their tests without a binary entry point.
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(
            tmp,
            "mathlib",
            """
pub fn add(a: i32, b: i32) -> i32 { a + b }
#[test]
fn adds() { assert_eq!(add(2, 3), 5); }
""",
        )
        res = run(["test"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "mathlib::adds ... ok" in res.stdout
        assert "1 passed; 0 failed" in res.stdout


def test_embedded_rust_targets():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(tmp / "util", "util", "pub fn answer() -> i32 { 42 }\n")
        app = tmp / "probe"
        write_app(app, "probe", "fn main() -> i32 { util::answer() }\n",
                  deps='\n[dependencies]\nutil = { path = "../util" }\n')
        for cpu in ("riscv32imc-unknown", "riscv32imac-unknown",
                    "xtensa-esp32", "xtensa-esp32s2", "xtensa-esp32s3"):
            target = cpu + "-none-elf"
            res = run(["build", "--release", "--target", target], cwd=app)
            assert res.returncode == 0, res.stderr
            data = (app / "target" / target / "release/bin/probe.elf").read_bytes()
            assert data[:6] == b"\x7fELF\x01\x01"
            assert int.from_bytes(data[18:20], "little") == (94 if cpu.startswith("xtensa") else 243)
        for chip, entry in (("esp32c2", 0x40380000), ("esp32c3", 0x40380000),
                            ("esp32c5", 0x40800000), ("esp32c6", 0x40800000),
                            ("esp32c61", 0x40800000), ("bl616", 0x62fc1000)):
            res = run(["build", "--release", "--target", chip], cwd=app)
            assert res.returncode == 0, res.stderr
            data = (app / "target" / chip / "release/bin/probe.elf").read_bytes()
            assert int.from_bytes(data[24:28], "little") == entry
            assert int.from_bytes(data[60:64], "little") == entry
        res = run(["run", "--target", target], cwd=app)
        assert res.returncode != 0 and "runner" in res.stderr, res.stderr


def test_targets_wasm_and_verilog():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        manifest = (
            "[package]\n"
            'name = "wasm-demo"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "[target.wasm]\n"
            'backend = "wasm"\n'
            "[target.fpga]\n"
            'backend = "verilog"\n'
            'flags = ["--gc-functions"]\n'
        )
        source = """
#[hw]
fn add(a: i32, b: i32) -> i32 { a + b }
fn main() -> i32 {
    add(20, 22)
}
"""
        write_project(tmp, manifest, source=source)
        res = run(["build", "--target", "wasm"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        wasm = tmp / "target" / "wasm" / "dev" / "bin" / "wasm-demo.wasm"
        assert wasm.is_file()
        assert wasm.read_bytes()[:4] == b"\x00asm"
        if shutil.which("node"):
            res = run(["run", "--target", "wasm"], cwd=tmp)
            assert res.returncode == 42, (res.returncode, res.stderr)
            # Exercise the generated runner beyond the former 1024-byte buffer.
            if os.pathconf(tmp, "PC_PATH_MAX") > 1400:
                deep = tmp.joinpath(*(["p" * 180] * 6))
                write_project(deep, manifest, source=source)
                res = run(["run", "--target", "wasm"], cwd=deep)
                assert res.returncode == 42, (res.returncode, res.stderr)
                assert (deep / "target/cfg/wasm-runner.js").is_file()

        res = run(["build", "--target", "fpga"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        verilog = tmp / "target" / "fpga" / "dev" / "rtl" / "wasm-demo.v"
        assert verilog.is_file()
        # Rust crate-local symbols carry a 64-bit crate hash.
        assert re.search(r"^module __cfc[0-9a-f]{16}__add\s*\(", verilog.read_text(), re.M)
        res = run(["run", "--target", "fpga"], cwd=tmp)
        assert res.returncode != 0
        assert "cannot be run directly" in res.stderr

        # Custom runner substitutes {artifact}.
        runner = tmp / "runner.js"
        runner.write_text("process.exit(0)\n")
        manifest2 = manifest + 'runner = ["node", "' + str(runner) + '", "{artifact}"]\n'
        # Attach runner to wasm target by replacing target section.
        manifest2 = (
            "[package]\n"
            'name = "wasm-demo"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "[target.wasm]\n"
            'backend = "wasm"\n'
            'runner = ["node", "' + str(runner) + '", "{artifact}"]\n'
        )
        write_project(tmp, manifest2, source=source)
        res = run(["run", "--target", "wasm"], cwd=tmp)
        assert res.returncode == 0, res.stderr

    if shutil.which("node"):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            manifest = (
                "[package]\n"
                'name = "wasm-print"\n'
                'version = "0.1.0"\n'
                'language = "rust"\n'
                'kind = "bin"\n'
                "[target.wasm]\n"
                'backend = "wasm"\n'
            )
            write_project(
                tmp,
                manifest,
                source='fn main() -> i32 { println!("wasm says {}", 42); 0 }\n',
            )
            res = run(["run", "--target", "wasm"], cwd=tmp)
            assert res.returncode == 0, res.stderr
            assert res.stdout == "wasm says 42\n", res.stdout


def test_declared_inputs():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_project(root, simple_manifest() + '\ninputs = ["src/*.rs", "config.txt"]\n')
        def build(expected):
            res = run(["build"], cwd=root)
            assert res.returncode == 0 and expected in res.stderr, res.stderr
            return (root / "cfpkg.lock").read_text()
        initial = build("Compiling")
        (root / "unrelated.rs").write_text("outside")
        assert build("Fresh") == initial
        if os.name != "nt":
            env = dict(os.environ, CFPKG_TRACE_INPUTS="1", CFPKG_NO_CACHE="0")
            res = run(["build"], cwd=root, env=env)
            assert "2 reused, 0 hashed" in res.stderr, res.stderr
            cache = root / "target/cfg/inputs-v1"
            cache.write_bytes(b"corrupt")
            res = run(["build"], cwd=root, env=env)
            assert "0 reused, 2 hashed" in res.stderr, res.stderr
            assert "Fresh demo" in res.stderr, res.stderr
        sibling = root / "src/other.rs"
        sibling.write_text("first")
        changed = build("Compiling")
        assert changed != initial
        before = sibling.stat()
        sibling.write_text("other")
        os.utime(sibling, ns=(before.st_atime_ns, before.st_mtime_ns))
        assert build("Compiling") != changed
        sibling.unlink()
        assert build("Compiling") == initial
        (root / "config.txt").write_text("new")
        assert build("Compiling") != initial


def test_ignored_build_outputs():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_project(root, simple_manifest())
        ignore = root / ".cfpkgignore"
        ignore.write_text("# outputs\n/examples/build/\nexample.bin\n.cfpkgignore\n")
        generated = root / "examples/build"
        generated.mkdir(parents=True)
        assert run(["build"], cwd=root).returncode == 0
        lock = root / "cfpkg.lock"
        original = lock.read_text()
        (generated / "large.bin").write_bytes(b"output")
        (root / "example.bin").write_bytes(b"output")
        res = run(["build"], cwd=root)
        assert res.returncode == 0 and "Fresh demo" in res.stderr, res.stderr
        assert lock.read_text() == original
        (root / "examples/build.rs").write_text("// tracked sibling")
        res = run(["build"], cwd=root)
        assert res.returncode == 0 and "Compiling demo" in res.stderr, res.stderr
        assert lock.read_text() != original
        ignore.write_text("# changed rules\n/examples/build/\nexample.bin\n")
        res = run(["build"], cwd=root)
        assert res.returncode == 0 and "Compiling demo" in res.stderr, res.stderr


def test_cache_lockfile_and_dep_rebuild():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(
            tmp / "base",
            "base",
            "pub fn value() -> i32 { 10 }\n",
        )
        app = tmp / "app"
        write_app(
            app,
            "app",
            "use base::value;\nfn main() -> i32 { println!(\"{}\", value()); 0 }\n",
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "10\n"
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        artifact = app / "target" / "host" / "dev" / "bin" / "app"
        mtime = artifact.stat().st_mtime_ns
        lock_path = app / "cfpkg.lock"
        lock_before = lock_path.read_text()
        assert 'name = "base"' in lock_before
        assert 'path = "../base"' in lock_before
        assert re.search(r'checksum = "[0-9a-f]{64}"', lock_before)

        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Fresh app v0.1.0 (dev)" in res.stderr
        assert "Compiling" not in res.stderr
        assert artifact.stat().st_mtime_ns == mtime
        assert lock_path.read_text() == lock_before

        # Editing the path dependency changes its checksum, rebuilds, and
        # updates the lockfile.
        (tmp / "base" / "src" / "lib.rs").write_text("pub fn value() -> i32 { 55 }\n")
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "55\n"
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        assert artifact.stat().st_mtime_ns != mtime
        lock_after = lock_path.read_text()
        assert lock_after != lock_before
        assert 'name = "base"' in lock_after

        res = run(["check"], cwd=app)
        assert res.returncode == 0, res.stderr
        res = run(["check"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Fresh app v0.1.0 (dev)" in res.stderr


def test_compiler_content_change():
    if os.name == "nt":
        return
    with tempfile.TemporaryDirectory() as tmp:
        app = Path(tmp) / "app"
        write_project(app, simple_manifest())
        compiler = Path(tmp) / "compiler"
        args = ["check", "--cfabric", str(compiler)]
        compiler.write_text("#!/bin/sh\nexit 0\n")
        compiler.chmod(0o755)
        before = compiler.stat()
        result = run(args, cwd=app)
        assert result.returncode == 0, result
        compiler.write_text("#!/bin/sh\nexit 1\n")
        os.utime(compiler, ns=(before.st_atime_ns, before.st_mtime_ns))
        result = run(args, cwd=app)
        assert result.returncode == 1 and "Fresh" not in result.stderr, result


def test_graph_and_check_cache():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        home = tmp / "cfpkg-home"
        env = dict(os.environ, CFPKG_HOME=str(home), CFPKG_OFFLINE="1",
                   CFPKG_ASSUME_DEPS_CHECKED="0")
        env.pop("CFPKG_NO_CACHE", None)
        write_lib(tmp / "base", "base",
                  "pub fn value() -> i32 { 10 }\n")
        app = tmp / "app"
        write_app(
            app, "app",
            "fn main() -> i32 { println!(\"{}\", base::value()); 0 }\n",
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        res = run(["check"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        graph_dir = home / "cache" / "graphs"
        check_dir = home / "cache" / "checks"
        assert len(list(graph_dir.glob("*.graph"))) == 1
        assert len(list(check_dir.glob("*.ok"))) == 1
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "status " in graph_text
        assert "trusted " not in graph_text
        ok_file = next(check_dir.glob("*.ok"))
        assert "cfpkg-check-v1" in ok_file.read_text()
        assert "cfabric " in ok_file.read_text()

        # Force the compiler invocation again: the resolved target graph must
        # come from the graph cache and the dependency from the check cache.
        shutil.rmtree(app / "target" / "cfg" / "fingerprints")
        res = run(["check"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert "Checking app v0.1.0 (dev)" in res.stderr
        assert len(list(graph_dir.glob("*.graph"))) == 1
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "trusted base\n" in graph_text

        # Changing the dependency tree/source invalidates its cached checksum;
        # a newly introduced type error must still be reported.
        (tmp / "base" / "src" / "lib.rs").write_text(
            "pub fn value() -> i32 { missing_symbol }\n"
        )
        res = run(["check"], cwd=app, env=env)
        assert res.returncode != 0
        assert "undefined variable 'missing_symbol'" in res.stderr
        assert len(list(graph_dir.glob("*.graph"))) >= 2


def test_assume_deps_checked_and_failure_progress():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        home = tmp / "cfpkg-home"
        env = dict(os.environ, CFPKG_HOME=str(home), CFPKG_OFFLINE="1",
                   CFPKG_ASSUME_DEPS_CHECKED="0")
        env.pop("CFPKG_NO_CACHE", None)
        write_lib(tmp / "d1", "d1", "pub fn a() -> i32 { 1 }\n")
        write_lib(tmp / "d2", "d2", "pub fn b() -> i32 { missing_symbol }\n")
        app = tmp / "app"
        write_app(
            app, "app", "fn main() -> i32 { d1::a() + d2::b() }\n",
            deps=('\n[dependencies]\n'
                  'd1 = { path = "../d1" }\n'
                  'd2 = { path = "../d2" }\n'),
        )
        res = run(["check"], cwd=app, env=env)
        assert res.returncode != 0
        assert "missing_symbol" in res.stderr
        check_dir = home / "cache" / "checks"
        ok_files = list(check_dir.glob("*.ok"))
        assert len(ok_files) == 1
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "trusted " not in graph_text

        # The dependency that completed before the failure is now cached.
        res = run(["check"], cwd=app, env=env)
        assert res.returncode != 0
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "trusted d1\n" in graph_text

        # Simulate a stale cfabric identity in the cache entry. By default the
        # dependency is rechecked; the explicit dev flag reuses it.
        ok_file = ok_files[0]
        text = ok_file.read_text()
        lines = text.splitlines()
        lines[1] = "cfabric stale-id"
        ok_file.write_text("\n".join(lines) + "\n")
        res = run(["check", "--assume-deps-checked"], cwd=app, env=env)
        assert res.returncode != 0
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "trusted d1\n" in graph_text

        res = run(["check"], cwd=app, env=env)
        assert res.returncode != 0
        graph_text = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "trusted d1\n" not in graph_text

        # Fixing the second dependency lets it complete and enter the cache.
        (tmp / "d2" / "src" / "lib.rs").write_text("pub fn b() -> i32 { 2 }\n")
        res = run(["check"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert len(list(check_dir.glob("*.ok"))) == 2

        # A successful relaxed check must not satisfy the next strict check.
        ok_file.write_text("\n".join(lines) + "\n")
        with (app / "src/main.rs").open("a") as source:
            source.write("\n")
        graph = app / "target/cfg/rust-crates.txt"
        res = run(["check", "--assume-deps-checked"], cwd=app, env=env)
        assert res.returncode == 0 and "trusted d1\n" in graph.read_text(), res
        res = run(["check"], cwd=app, env=env)
        assert res.returncode == 0 and "trusted d1\n" not in graph.read_text(), res


def test_workspace_restore_failure():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "workspace"
        root.mkdir()
        (root / "cfabric.toml").write_text('[workspace]\nmembers = ["app"]\n')
        # A successful runner can still make the original directory unavailable.
        runner = root / "move.py"
        runner.write_text("from pathlib import Path\n"
                          "root = Path(__file__).parent\n"
                          "root.rename(root.with_name('moved'))\n")
        target = f'[target.host]\nrunner = ["python3", "{runner}"]\n'
        write_project(root / "app", simple_manifest("app", target))
        res = run(["run", "-p", "app"], cwd=root)
        assert res.returncode != 0
        assert "cannot restore working directory" in res.stderr, res.stderr


def test_workspaces():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "cfabric.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
            'exclude = ["crates/ignored"]\n'
        )
        shared = tmp / "crates" / "shared"
        app1 = tmp / "crates" / "app1"
        app2 = tmp / "crates" / "app2"
        ignored = tmp / "crates" / "ignored"
        write_lib(
            shared,
            "shared",
            "pub fn value() -> i32 { 40 }\n"
            "#[test]\nfn shared_test() { assert_eq!(value(), 40); }\n",
        )
        dep = '\n[dependencies]\nshared = { path = "../shared" }\n'
        write_app(
            app1,
            "app1",
            "use shared::value;\n"
            "#[test]\nfn app1_test() { assert!(value() > 0); }\n"
            "fn main() -> i32 { println!(\"{}\", value() + 1); 0 }\n",
            deps=dep,
        )
        write_app(
            app2,
            "app2",
            "use shared::value;\n"
            "#[test]\nfn app2_test() { assert!(value() > 0); }\n"
            "fn main() -> i32 { println!(\"{}\", value() + 2); 0 }\n",
            deps=dep,
        )
        write_app(ignored, "ignored", "fn main() -> i32 { 0 }\n")
        ignored_manifest = (ignored / "cfabric.toml").read_text()
        (ignored / "cfabric.toml").write_text(ignored_manifest + dep)

        # Build every member from the workspace root using the shared target dir.
        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        bin1 = tmp / "target" / "host" / "dev" / "bin" / "app1"
        bin2 = tmp / "target" / "host" / "dev" / "bin" / "app2"
        assert bin1.is_file() and bin2.is_file()
        assert not (tmp / "target" / "host" / "dev" / "bin" / "ignored").exists()
        assert "Compiling app1 v0.1.0 (dev)" in res.stderr
        assert "Compiling app2 v0.1.0 (dev)" in res.stderr
        assert "Compiling shared v0.1.0 (dev)" in res.stderr
        assert (tmp / "target/host/dev/lib/libshared.o").is_file()
        res = run(["build", "-p", "shared", "--lib"], cwd=tmp)
        assert res.returncode == 0 and "Fresh shared" in res.stderr, res.stderr

        lock = (tmp / "cfpkg.lock").read_text()
        for name in ('"app1"', '"app2"', '"shared"'):
            assert f"name = {name}" in lock
        assert "ignored" not in lock

        # Shared workspace lockfile -> no-op rebuild is fresh.
        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh") == 3, res.stderr

        # Package selection and workspace run.
        res = run(["run", "-p", "app1"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "41\n"
        res = run(["run"], cwd=tmp)
        assert res.returncode != 0
        assert "multiple binaries" in res.stderr
        res = run(["run", "--package=app2"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "-p", "missing"], cwd=tmp)
        assert res.returncode != 0
        assert "not a member" in res.stderr

        # Building inside a member uses the workspace target directory.
        res = run(["build"], cwd=app1)
        assert res.returncode == 0, res.stderr
        assert "Fresh app1 v0.1.0 (dev)" in res.stderr
        assert not (app1 / "target").exists()
        assert bin1.is_file()

        # Editing a shared library rebuilds both dependent members.
        (shared / "src" / "lib.rs").write_text(
            "pub fn value() -> i32 { 50 }\n"
            "#[test]\nfn shared_test() { assert_eq!(value(), 50); }\n"
        )
        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Compiling app1 v0.1.0 (dev)" in res.stderr
        assert "Compiling app2 v0.1.0 (dev)" in res.stderr
        res = run(["run", "-p", "app1"], cwd=tmp)
        assert res.stdout == "51\n"

        # Workspace tests run for every member.
        res = run(["test"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "shared::shared_test ... ok" in res.stdout
        assert "app1::app1_test ... ok" in res.stdout
        assert "app2::app2_test ... ok" in res.stdout
        res = run(["test", "-p", "app1"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1::app1_test ... ok" in res.stdout
        assert "app2::app2_test" not in res.stdout

        res = run(["clean"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert not (tmp / "target").exists()


def test_multiple_binary_targets():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        manifest = (
            "[package]\n"
            'name = "multi"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[[bin]]\n"
            'name = "one"\n'
            'path = "src/one.rs"\n'
            "\n"
            "[[bin]]\n"
            'name = "two"\n'
            'path = "src/two.rs"\n'
        )
        write_project(tmp, manifest, source=None)
        (tmp / "src" / "one.rs").write_text(
            'fn main() -> i32 { println!("one"); 0 }\n'
            "#[test]\nfn one_test() { assert!(true); }\n"
        )
        (tmp / "src" / "two.rs").write_text(
            'fn main() -> i32 { println!("two"); 0 }\n'
            "#[test]\nfn two_test() { assert!(true); }\n"
        )

        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        one_bin = tmp / "target" / "host" / "dev" / "bin" / "one"
        two_bin = tmp / "target" / "host" / "dev" / "bin" / "two"
        assert one_bin.is_file() and two_bin.is_file()
        assert res.stderr.count("Compiling multi v0.1.0 (dev)") == 2
        mtime_one = one_bin.stat().st_mtime_ns
        mtime_two = two_bin.stat().st_mtime_ns

        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh multi v0.1.0 (dev)") == 2
        assert "Compiling" not in res.stderr
        assert one_bin.stat().st_mtime_ns == mtime_one
        assert two_bin.stat().st_mtime_ns == mtime_two

        # Rebuilding only one binary leaves the other untouched.
        (tmp / "src" / "one.rs").write_text(
            'fn main() -> i32 { println!("one!"); 0 }\n'
            "#[test]\nfn one_test() { assert!(true); }\n"
        )
        res = run(["build", "--bin", "one"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "Compiling multi v0.1.0 (dev)" in res.stderr
        assert one_bin.stat().st_mtime_ns != mtime_one
        assert two_bin.stat().st_mtime_ns == mtime_two

        res = run(["run"], cwd=tmp)
        assert res.returncode != 0
        assert "multiple binary targets; use --bin" in res.stderr
        res = run(["run", "--bin", "one"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "one!\n"
        res = run(["run", "--bin=two"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "two\n"
        res = run(["run", "--bin", "missing"], cwd=tmp)
        assert res.returncode != 0
        assert "unknown binary target 'missing'" in res.stderr

        res = run(["check"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Checking multi v0.1.0 (dev)") == 2
        res = run(["check"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh multi v0.1.0 (dev)") == 2
        res = run(["check", "--bin", "two"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh multi v0.1.0 (dev)") == 1
        res = run(["check", "--lib"], cwd=tmp)
        assert res.returncode != 0
        assert "has no library target" in res.stderr
        res = run(["build", "--lib"], cwd=tmp)
        assert res.returncode != 0
        assert "has no library target" in res.stderr

        res = run(["test"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "one::one_test ... ok" in res.stdout
        assert "two::two_test ... ok" in res.stdout
        assert "test result: ok. 2 passed; 0 failed" in res.stdout
        res = run(["test", "--bin", "one"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "one::one_test ... ok" in res.stdout
        assert "two_test" not in res.stdout
        assert "test result: ok. 1 passed; 0 failed" in res.stdout

        res = run(["build", "--bin", "one", "--lib"], cwd=tmp)
        assert res.returncode == 2
        assert "cannot be combined" in res.stderr
        res = run(["build", "--bin"], cwd=tmp)
        assert res.returncode == 2
        assert "--bin requires a target name" in res.stderr


def test_mixed_library_and_binary_package():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        demo = tmp / "demo"
        manifest = (
            "[package]\n"
            'name = "demo"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[lib]\n"
            'name = "calc"\n'
            'path = "src/lib.rs"\n'
            "\n"
            "[[bin]]\n"
            'name = "tool"\n'
            'path = "src/main.rs"\n'
        )
        write_project(demo, manifest, source=None)
        (demo / "src" / "lib.rs").write_text(
            "pub fn value() -> i32 { 40 }\n"
            "#[test]\nfn calc_test() { assert_eq!(value(), 40); }\n"
        )
        (demo / "src" / "main.rs").write_text(
            "use calc::value;\n"
            "#[test]\nfn tool_test() { assert!(value() > 0); }\n"
            'fn main() -> i32 { println!("{}", value() + 2); 0 }\n'
        )

        res = run(["build"], cwd=demo)
        assert res.returncode == 0, res.stderr
        tool_bin = demo / "target" / "host" / "dev" / "bin" / "tool"
        assert tool_bin.is_file()
        assert "Compiling demo v0.1.0 (dev)" in res.stderr

        res = run(["run", "--bin", "tool"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        assert "Fresh demo v0.1.0 (dev)" in res.stderr

        res = run(["check"], cwd=demo)
        assert res.returncode == 0, res.stderr
        res = run(["check", "--lib"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh demo v0.1.0 (dev)") == 1
        res = run(["check", "--bin", "tool"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stderr.count("Fresh demo v0.1.0 (dev)") == 1

        res = run(["test", "--lib"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "calc::calc_test ... ok" in res.stdout
        assert "tool_test" not in res.stdout
        res = run(["test", "--bin", "tool"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "tool_test ... ok" in res.stdout
        res = run(["build", "--lib"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert (demo / "target/host/dev/lib/libcalc.o").is_file()
        res = run(["run", "--lib"], cwd=demo)
        assert res.returncode != 0
        assert "cannot run a library target" in res.stderr

        # A mixed package can be used as a path dependency through its library.
        app = tmp / "app"
        write_app(
            app,
            "app",
            "use calc::value;\n"
            'fn main() -> i32 { println!("{}", value()); 0 }\n',
            deps='\n[dependencies]\ndemo = { path = "../demo" }\n',
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "40\n"


def test_import_cargo_multiple_and_mixed_targets():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "src" / "bin").mkdir(parents=True)
        (tmp / "Cargo.toml").write_text(
            "[package]\n"
            'name = "multi"\n'
            'version = "0.1.0"\n'
        )
        (tmp / "src" / "lib.rs").write_text("pub fn value() -> i32 { 40 }\n")
        (tmp / "src" / "main.rs").write_text(
            "use multi::value;\n"
            'fn main() -> i32 { println!("{}", value() + 2); 0 }\n'
        )
        (tmp / "src" / "bin" / "helper.rs").write_text(
            'fn main() -> i32 { println!("helper"); 0 }\n'
        )
        res = run(["import", "cargo"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        manifest = (tmp / "cfpkg.toml").read_text()
        assert 'kind = "bin"' in manifest
        assert "[lib]" in manifest
        assert manifest.count("[[bin]]") == 2
        assert 'name = "multi"' in manifest
        assert 'name = "helper"' in manifest

        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert (tmp / "target" / "host" / "dev" / "bin" / "multi").is_file()
        assert (tmp / "target" / "host" / "dev" / "bin" / "helper").is_file()
        res = run(["run", "--bin", "multi"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "--bin", "helper"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "helper\n"


def test_workspace_target_filters():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "cfabric.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
        )
        for name, message in (("app1", "41"), ("app2", "42")):
            member = tmp / "crates" / name
            write_app(
                member,
                name,
                f'fn main() -> i32 {{ println!("{message}"); 0 }}\n',
            )

        res = run(["run", "--bin", "app2"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "--bin", "missing"], cwd=tmp)
        assert res.returncode != 0
        assert "defines binary target 'missing'" in res.stderr
        res = run(["check", "--bin", "app1"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1" in res.stderr
        # Only app1 was checked, not app2.
        assert res.stderr.count("Checking app1 v0.1.0 (dev)") == 1
        assert "app2" not in res.stderr
        res = run(["run", "-p", "app1", "--bin", "app1"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "41\n"


def test_dependency_renames_and_aliases():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        real = tmp / "real"
        write_lib(real, "real", "pub fn value() -> i32 { 40 }\n")

        app1 = tmp / "app1"
        write_app(
            app1,
            "app1",
            "use alias::value;\n"
            'fn main() -> i32 { println!("{}", value()); 0 }\n',
            deps='\n[dependencies]\nalias = { package = "real", path = "../real" }\n',
        )
        res = run(["run"], cwd=app1)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "40\n"
        graph = (app1 / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate alias " in graph
        assert "dep app1 alias" in graph
        lock = (app1 / "cfpkg.lock").read_text()
        assert 'name = "real"' in lock
        assert 'deps = ["real"]' in lock

        # A dependency key that differs from the package name needs package = "..." .
        bad = tmp / "bad"
        write_app(
            bad,
            "bad",
            "use alias::value;\nfn main() -> i32 { println!(\"{}\", value()); 0 }\n",
            deps='\n[dependencies]\nalias = { path = "../real" }\n',
        )
        res = run(["build"], cwd=bad)
        assert res.returncode != 0
        assert "use package = \"real\" to rename" in res.stderr

        # The same package can be exposed through two aliases at once.
        app2 = tmp / "app2"
        write_app(
            app2,
            "app2",
            "fn main() -> i32 { println!(\"{}\", foo::value() + bar::value()); 0 }\n",
            deps=(
                "\n[dependencies]\n"
                'foo = { package = "real", path = "../real" }\n'
                'bar = { package = "real", path = "../real" }\n'
            ),
        )
        res = run(["run"], cwd=app2)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "80\n"
        graph = (app2 / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate foo " in graph and "crate bar " in graph
        assert "dep app2 foo" in graph and "dep app2 bar" in graph
        lock = (app2 / "cfpkg.lock").read_text()
        assert 'deps = ["real"]' in lock
        assert '"real", "real"' not in lock


def test_optional_dependencies_and_features():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(tmp / "maybe", "maybe", "pub fn magic() -> i32 { 7 }\n")

        opt = tmp / "opt"
        write_project(
            opt,
            "[package]\n"
            'name = "opt"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[dependencies]\n"
            'maybe = { path = "../maybe", optional = true }\n'
            "\n"
            "[features]\n"
            'default = ["with-maybe"]\n'
            'with-maybe = ["dep:maybe"]\n',
            source=(
                '#[cfg(feature = "with-maybe")]\n'
                'fn main() -> i32 { println!("{}", maybe::magic()); 0 }\n'
                '#[cfg(not(feature = "with-maybe"))]\n'
                'fn main() -> i32 { println!("none"); 0 }\n'
            ),
        )
        res = run(["run"], cwd=opt)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"
        graph = (opt / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate maybe " in graph
        assert "dep opt maybe" in graph

        res = run(["run"], cwd=opt)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"
        assert "Fresh opt v0.1.0 (dev)" in res.stderr

        res = run(["run", "--no-default-features"], cwd=opt)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\n"
        graph = (opt / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate maybe " not in graph
        res = run(["run", "--no-default-features", "--features", "with-maybe"],
                  cwd=opt)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"

        # Optional dependencies also get an implicit feature of the same name.
        implicit = tmp / "implicit"
        write_project(
            implicit,
            "[package]\n"
            'name = "implicit"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[dependencies]\n"
            'maybe = { path = "../maybe", optional = true }\n'
            "\n"
            "[features]\n"
            'default = ["maybe"]\n',
            source=(
                '#[cfg(feature = "maybe")]\n'
                'fn main() -> i32 { println!("{}", maybe::magic()); 0 }\n'
                '#[cfg(not(feature = "maybe"))]\n'
                'fn main() -> i32 { println!("none"); 0 }\n'
            ),
        )
        res = run(["run"], cwd=implicit)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"
        res = run(["run", "--no-default-features"], cwd=implicit)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\n"


def test_dependency_feature_propagation():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        lib = tmp / "featlib"
        write_lib(
            lib,
            "featlib",
            '#[cfg(feature = "magic")]\n'
            "pub fn value() -> i32 { 42 }\n"
            '#[cfg(not(feature = "magic"))]\n'
            "pub fn value() -> i32 { 1 }\n",
            deps='\n[features]\ndefault = ["magic"]\nmagic = []\n',
        )
        main = 'fn main() -> i32 { println!("{}", featlib::value()); 0 }\n'

        default_app = tmp / "default-app"
        write_app(
            default_app,
            "default-app",
            main,
            deps='\n[dependencies]\nfeatlib = { path = "../featlib" }\n',
        )
        res = run(["run"], cwd=default_app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        no_default = tmp / "no-default"
        write_app(
            no_default,
            "no-default",
            main,
            deps=(
                "\n[dependencies]\n"
                'featlib = { path = "../featlib", default-features = false }\n'
            ),
        )
        res = run(["run"], cwd=no_default)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "1\n"

        explicit = tmp / "explicit"
        write_app(
            explicit,
            "explicit",
            main,
            deps=(
                "\n[dependencies]\n"
                'featlib = { path = "../featlib", default-features = false, '
                'features = ["magic"] }\n'
            ),
        )
        res = run(["run"], cwd=explicit)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        member = tmp / "member"
        write_app(
            member,
            "member",
            main,
            deps=(
                "\n[dependencies]\n"
                'featlib = { path = "../featlib", default-features = false }\n'
                "\n[features]\n"
                'default = ["boost"]\n'
                'boost = ["featlib/magic"]\n'
            ),
        )
        res = run(["run"], cwd=member)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "--no-default-features"], cwd=member)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "1\n"


def test_import_cargo_dependency_features():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        real = tmp / "real"
        (real / "src").mkdir(parents=True)
        (real / "Cargo.toml").write_text(
            "[package]\n"
            'name = "real"\n'
            'version = "0.2.0"\n'
            "\n"
            "[features]\n"
            'default = ["magic"]\n'
            "magic = []\n"
        )
        (real / "src" / "lib.rs").write_text(
            '#[cfg(feature = "magic")]\n'
            "pub fn value() -> i32 { 42 }\n"
            '#[cfg(not(feature = "magic"))]\n'
            "pub fn value() -> i32 { 1 }\n"
        )
        maybe = tmp / "maybe"
        (maybe / "src").mkdir(parents=True)
        (maybe / "Cargo.toml").write_text(
            "[package]\n"
            'name = "maybe"\n'
            'version = "0.1.0"\n'
        )
        (maybe / "src" / "lib.rs").write_text("pub fn magic() -> i32 { 7 }\n")

        app = tmp / "app"
        (app / "src").mkdir(parents=True)
        (app / "Cargo.toml").write_text(
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            "\n"
            "[dependencies]\n"
            'alias = { package = "real", path = "../real", '
            'default-features = false, features = ["magic"] }\n'
            'maybe = { path = "../maybe", optional = true }\n'
            "\n"
            "[features]\n"
            'default = ["with-maybe"]\n'
            'with-maybe = ["dep:maybe"]\n'
            'extra = ["alias/magic"]\n'
        )
        (app / "src" / "main.rs").write_text(
            '#[cfg(feature = "with-maybe")]\n'
            'fn main() -> i32 { println!("{} {}", alias::value(), maybe::magic()); 0 }\n'
            '#[cfg(not(feature = "with-maybe"))]\n'
            'fn main() -> i32 { println!("{}", alias::value()); 0 }\n'
        )
        for pkg in (real, maybe, app):
            res = run(["import", "cargo"], cwd=pkg)
            assert res.returncode == 0, res.stderr
        manifest = (app / "cfpkg.toml").read_text()
        assert 'alias = { path = "../real", package = "real", default-features = false, features = ["magic"] }' in manifest
        assert 'maybe = { path = "../maybe", optional = true }' in manifest
        assert 'with-maybe = ["dep:maybe"]' in manifest
        assert 'extra = ["alias/magic"]' in manifest

        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42 7\n"
        res = run(["run", "--no-default-features"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"


def test_tree_and_metadata():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "cfabric.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
        )
        base = tmp / "crates" / "base"
        write_lib(base, "base", "pub fn value() -> i32 { 40 }\n")
        maybe = tmp / "crates" / "maybe"
        write_lib(maybe, "maybe", "pub fn extra() -> i32 { 2 }\n")
        app = tmp / "crates" / "app"
        write_project(
            app,
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[dependencies]\n"
            'base = { path = "../base" }\n'
            'maybe = { path = "../maybe", optional = true }\n'
            "\n"
            "[features]\n"
            'default = ["with-maybe"]\n'
            'with-maybe = ["dep:maybe"]\n',
            source=(
                "use base::value;\n"
                '#[cfg(feature = "with-maybe")]\n'
                "#[allow(dead_code)]\n"
                "fn extra() -> i32 { maybe::extra() }\n"
                'fn main() -> i32 { println!("{}", value()); 0 }\n'
            ),
        )

        res = run(["tree"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "app v0.1.0 " in res.stdout
        assert "base v0.1.0 " in res.stdout
        assert "maybe v0.1.0 " in res.stdout
        assert "├──" in res.stdout or "└──" in res.stdout
        res = run(["tree", "--depth", "1"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "base v0.1.0 " in res.stdout
        res = run(["tree", "--depth", "0"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "app v0.1.0 " in res.stdout
        assert "base v0.1.0 " not in res.stdout
        res = run(["tree", "--no-default-features"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "base v0.1.0 " in res.stdout
        assert "maybe v0.1.0 " not in res.stdout
        res = run(["tree"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app v0.1.0 " in res.stdout
        assert "base v0.1.0 " in res.stdout
        assert "maybe v0.1.0 " in res.stdout
        res = run(["tree", "--workspace"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "app v0.1.0 " in res.stdout
        assert "maybe v0.1.0 " in res.stdout
        res = run(["tree", "-p", "base"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "base v0.1.0 " in res.stdout
        assert "app v0.1.0 " not in res.stdout
        res = run(["tree", "-p", "missing"], cwd=tmp)
        assert res.returncode != 0
        assert "not a member" in res.stderr or "not found" in res.stderr
        res = run(["tree", "--depth", "bad"], cwd=app)
        assert res.returncode == 2
        assert "invalid depth" in res.stderr
        res = run(["tree", "--bad-option"], cwd=app)
        assert res.returncode == 2
        assert "unknown option" in res.stderr

        res = run(["metadata"], cwd=app)
        assert res.returncode == 0, res.stderr
        meta = json.loads(res.stdout)
        assert meta["version"] == 1
        assert re.fullmatch(r"\d+\.\d+\.\d+", meta["cfpkg_version"])
        assert Path(meta["workspace_root"]) == tmp.resolve()
        assert Path(meta["target_directory"]) == (tmp / "target").resolve()
        names = sorted(pkg["name"] for pkg in meta["packages"])
        assert names == ["app", "base", "maybe"]
        members = sorted(meta["workspace_members"])
        assert len(members) == 3
        app_pkg = next(pkg for pkg in meta["packages"] if pkg["name"] == "app")
        assert app_pkg["id"] in members
        assert any(m == app_pkg["id"] for m in members)
        assert any(t["name"] == "app" and t["kind"] == ["bin"]
                   for t in app_pkg["targets"])
        assert app_pkg["features"] == {
            "default": ["with-maybe"],
            "with-maybe": ["dep:maybe"],
        }
        deps = {dep["name"]: dep for dep in app_pkg["dependencies"]}
        assert Path(deps["base"]["path"]) == base.resolve()
        assert deps["maybe"]["optional"] is True
        assert meta["resolve"]["root"] == app_pkg["id"]
        resolve_nodes = {node["id"]: node for node in meta["resolve"]["nodes"]}
        app_node = resolve_nodes[app_pkg["id"]]
        base_pkg = next(pkg for pkg in meta["packages"] if pkg["name"] == "base")
        assert base_pkg["id"] in app_node["dependencies"]
        assert "default" in app_node["features"]
        assert "with-maybe" in app_node["features"]

        res = run(["metadata"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        ws_meta = json.loads(res.stdout)
        assert ws_meta["resolve"]["root"] is None
        assert len(ws_meta["workspace_members"]) == 3

        res = run(["metadata", "--no-deps"], cwd=app)
        assert res.returncode == 0, res.stderr
        nd_meta = json.loads(res.stdout)
        assert len(nd_meta["packages"]) == 3
        assert nd_meta["resolve"] is None

        res = run(["metadata", "--format-version", "1"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert json.loads(res.stdout)["version"] == 1
        res = run(["metadata", "--format-version=2"], cwd=app)
        assert res.returncode != 0
        assert "unsupported metadata format version" in res.stderr
        res = run(["metadata", "--bad-option"], cwd=app)
        assert res.returncode == 2
        assert "unknown option" in res.stderr


def test_add_and_remove_commands():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        base = tmp / "base"
        extra = tmp / "extra"
        write_lib(base, "base", "pub fn value() -> i32 { 40 }\n")
        write_lib(
            extra,
            "extra",
            "pub fn more() -> i32 { 2 }\n",
            deps='\n[features]\na = []\nb = []\n',
        )
        app = tmp / "app"
        write_project(
            app,
            "# top comment\n"
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[features]\n"
            'default = []\n',
            source=(
                "use base::value;\n"
                'fn main() -> i32 { println!("{}", value()); 0 }\n'
            ),
        )

        res = run(["add", "base", "--path", "../base"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Added base to [dependencies]" in res.stdout
        manifest = (app / "cfabric.toml").read_text()
        assert "# top comment" in manifest
        assert 'base = { path = "../base" }' in manifest
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "40\n"

        # Updating an existing dependency replaces its entry.
        res = run(["add", "base", "--path", "../base", "--optional"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Updated base in [dependencies]" in res.stdout
        manifest = (app / "cfabric.toml").read_text()
        assert manifest.count('base = { path = "../base"') == 1
        assert "optional = true" in manifest

        res = run(
            ["add", "alias", "--package", "extra", "--path", "../extra",
             "--no-default-features", "--features", "a,b"],
            cwd=app,
        )
        assert res.returncode == 0, res.stderr
        manifest = (app / "cfabric.toml").read_text()
        assert ('alias = { path = "../extra", package = "extra", '
                'default-features = false, features = ["a", "b"] }') in manifest

        res = run(
            ["add", "basedev", "--package", "base", "--path", "../base",
             "--dev"],
            cwd=app,
        )
        assert res.returncode == 0, res.stderr
        assert "Added basedev to [dev-dependencies]" in res.stdout
        manifest = (app / "cfabric.toml").read_text()
        assert "[dev-dependencies]" in manifest
        assert 'basedev = { path = "../base", package = "base" }' in manifest

        res = run(["tree"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "base v0.1.0 " in res.stdout
        assert "extra v0.1.0 " in res.stdout

        res = run(["remove", "base"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Removed base from [dependencies]" in res.stdout
        manifest = (app / "cfabric.toml").read_text()
        assert 'base = { path = "../base", optional = true }' not in manifest
        assert "basedev" in manifest
        res = run(["remove", "basedev", "--dev"], cwd=app)
        assert res.returncode == 0, res.stderr
        manifest = (app / "cfabric.toml").read_text()
        assert "basedev" not in manifest
        res = run(["remove", "missing"], cwd=app)
        assert res.returncode != 0
        assert "not found in [dependencies]" in res.stderr

        # Feature references protect optional dependencies from removal.
        dep = tmp / "maybe"
        write_lib(dep, "maybe", "pub fn m() -> i32 { 1 }\n")
        write_project(
            app,
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[dependencies]\n"
            'maybe = { path = "../maybe", optional = true }\n'
            "\n"
            "[features]\n"
            'default = ["with-maybe"]\n'
            'with-maybe = ["dep:maybe"]\n',
        )
        res = run(["remove", "maybe"], cwd=app)
        assert res.returncode != 0
        assert "referenced by feature 'with-maybe'" in res.stderr

        # Error handling.
        res = run(["add", "base"], cwd=app)
        assert res.returncode == 2
        assert "missing --path" in res.stderr
        res = run(["add", "bad name", "--path", "../base"], cwd=app)
        assert res.returncode == 2
        assert "invalid dependency name" in res.stderr
        res = run(["add", "base", "--path", "../missing"], cwd=app)
        assert res.returncode != 0
        assert "is not a directory" in res.stderr
        res = run(["add", "wrong", "--path", "../base"], cwd=app)
        assert res.returncode != 0
        assert "use --package base to rename" in res.stderr
        res = run(["remove", "base", "--dev"], cwd=app)
        assert res.returncode != 0
        assert "not found in [dev-dependencies]" in res.stderr
        res = run(["add", "--bad-option"], cwd=app)
        assert res.returncode == 2
        assert "unknown option" in res.stderr


def test_install_workspace_and_archive():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        ws = tmp / "ws"
        write_lib(tmp / "core", "core", "pub fn two() -> i32 { 2 }\n")
        write_app(
            ws / "crates" / "a", "a",
            'fn main() -> i32 { println!("a{}", core::two()); 0 }\n',
            deps='\n[dependencies]\ncore = { path = "../../../core" }\n',
        )
        write_app(ws / "crates" / "b", "b",
                  'fn main() -> i32 { println!("b"); 0 }\n')
        write_project(ws, "[workspace]\nmembers = [\"crates/*\"]\n", None)
        placeholder = ws / "src" / "main.rs"
        if placeholder.exists():
            placeholder.unlink()

        prefix = tmp / "prefix_all"
        res = run(["install", "--workspace", "--root", str(prefix)], cwd=ws)
        assert res.returncode == 0, res.stderr
        assert (prefix / "bin" / "a").is_file()
        assert (prefix / "bin" / "b").is_file()
        r = subprocess.run([str(prefix / "bin" / "a")],
                           capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout == "a2\n"

        one = tmp / "prefix_one"
        res = run(["install", "-p", "b", "--root", str(one)], cwd=ws)
        assert res.returncode == 0, res.stderr
        assert (one / "bin" / "b").is_file()
        assert not (one / "bin" / "a").exists()

        # duplicate binary names across selected members are rejected
        dup = ws / "crates" / "c"
        write_app(dup, "c", 'fn main() -> i32 { 0 }\n')
        manifest = (dup / "cfabric.toml").read_text().replace(
            'name = "c"', 'name = "c"')
        (dup / "cfabric.toml").write_text(
            manifest + '\n[[bin]]\nname = "a"\npath = "src/main.rs"\n')
        res = run(["install", "--workspace", "--root", str(tmp / "dup")],
                  cwd=ws)
        assert res.returncode != 0
        assert "multiple workspace members install binary 'a'" in res.stderr
        shutil.rmtree(dup)

        archive = tmp / "ws.tar"
        res = run(["package", "--output", str(archive)], cwd=ws)
        assert res.returncode == 0, res.stderr
        arch_prefix = tmp / "prefix_archive"
        res = run(["install", "--archive", str(archive), "--workspace",
                   "--root", str(arch_prefix)], cwd=tmp)
        assert res.returncode == 0, res.stderr
        r = subprocess.run([str(arch_prefix / "bin" / "a")],
                           capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout == "a2\n"

        # source distribution archives with a top-level directory work too
        single = tmp / "single"
        write_app(single, "single",
                  'fn main() -> i32 { println!("single"); 0 }\n')
        dist_archive = tmp / "single.tar.gz"
        res = run(["dist", "--output", str(dist_archive)], cwd=single)
        assert res.returncode == 0, res.stderr
        dist_prefix = tmp / "prefix_dist"
        res = run(["install", "--archive", str(dist_archive),
                   "--root", str(dist_prefix)], cwd=tmp)
        assert res.returncode == 0, res.stderr
        r = subprocess.run([str(dist_prefix / "bin" / "single")],
                           capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout == "single\n"


def test_rust_library_metadata_artifacts():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        lib = tmp / "mathlib"
        write_lib(lib, "mathlib", "pub fn add(a: i32, b: i32) -> i32 { a + b }\n")
        res = run(["build", "--lib"], cwd=lib)
        assert res.returncode == 0, res.stderr
        obj = lib / "target/host/dev/lib/libmathlib.o"
        meta = lib / "target/host/dev/lib/libmathlib.o.cfrmeta"
        assert obj.is_file() and meta.is_file()
        text = meta.read_text()
        assert text.startswith("cfrmeta 1\ncrate mathlib\n")
        assert "arch " in text and "config-count " in text and "functions " in text
        # Cached library build validates the metadata sidecar.
        res = run(["build", "--lib"], cwd=lib)
        assert res.returncode == 0 and "Fresh mathlib" in res.stderr
        meta.write_text("broken\n")
        res = run(["build", "--lib"], cwd=lib)
        assert res.returncode == 0, res.stderr
        assert meta.read_text().startswith("cfrmeta 1\ncrate mathlib\n")
        # A library with an external dependency validates per-crate metadata
        # on split-object rebuilds.
        app = tmp / "app"
        write_app(app, "app",
                  'fn main() -> i32 { println!("{}", mathlib::add(2, 3)); 0 }\n',
                  deps='\n[dependencies]\nmathlib = { path = "../mathlib" }\n')
        res = run(["run"], cwd=app)
        assert res.returncode == 0 and res.stdout == "5\n", res.stderr
        obj2 = app / "target/cfg/objects/host/dev/mathlib.o"
        assert obj2.is_file() and (obj2.parent / "mathlib.o.cfrmeta").is_file()


def test_cfg_include_dependency():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        lib = tmp / "board"
        write_lib(lib, "board",
                  '#[cfg(feature="a")] include!("a.rs");\n'
                  '#[cfg(feature="b")] include!("b.rs");\n',
                  deps='\n[features]\na = []\nb = []\n')
        for index, name in enumerate(("a", "b")):
            (lib / "src" / (name + ".rs")).write_text(
                "pub fn first() -> i32 { 9 }\n" +
                f"pub fn second() -> i32 {{ {index} }}\n")
        write_app(tmp / "app", "app",
                  'fn main() -> i32 { println!("{}", board::second()); 0 }\n',
                  deps='\n[dependencies]\nboard = { path = "../board", features = ["b"] }\n')
        res = run(["run"], cwd=tmp / "app")
        assert res.returncode == 0 and res.stdout == "1\n", res.stderr


def test_host_build_dependencies():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        helper = tmp / "helper"
        (helper / "src").mkdir(parents=True)
        (helper / "build.rs").write_text('fn main() { println!("cargo:rustc-cfg=host_ready"); }\n')
        write_lib(helper, "helper", '#[cfg(all(host_ready, feature="generate"))] pub fn value() -> i32 { 42 }\n',
                  deps='\n[features]\ngenerate = []\n')
        write_app(app, "app", '#[cfg(generated)] fn main() -> i32 { 0 }\n',
                  deps='\n[build-dependencies]\nhelper = { path = "../helper", features = ["generate"] }\n')
        (app / "build.rs").write_text(
            'fn main() { if helper::value() == 42 { println!("cargo:rustc-cfg=generated"); } }\n')
        res = run(["build", "--target", "esp32c6"], cwd=app)
        assert res.returncode == 0, res.stderr
        cfg = app / "target/cfg"
        assert "crate helper " not in (cfg / "rust-crates.txt").read_text()
        assert "crate helper " in next(cfg.glob("build/*/host-crates.txt")).read_text()
        (helper / "src/lib.rs").write_text("pub fn value() -> i32 { 0 }\n")
        res = run(["build", "--target", "esp32c6"], cwd=app)
        assert res.returncode != 0, res.stderr


def test_build_scripts():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        manifest = (
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
        )
        write_project(
            app,
            manifest,
            source=(
                '#[cfg(from_build)]\n'
                'fn main() -> i32 { println!("from"); 0 }\n'
                '#[cfg(other_cfg)]\n'
                'fn main() -> i32 { println!("other"); 0 }\n'
                '#[cfg(not(any(from_build, other_cfg)))]\n'
                'fn main() -> i32 { println!("none"); 0 }\n'
            ),
        )
        (app / "build.rs").write_text(
            "fn main() {\n"
            '    println!("cargo:rerun-if-changed=src/main.rs");\n'
            '    println!("cargo:rustc-check-cfg=cfg(from_build)");\n'
            '    println!("cargo:rustc-cfg=from_build");\n'
            '    println!("cargo:warning=hello from build");\n'
            "}\n"
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "from\n"
        assert "warning: app: hello from build" in res.stderr
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "from\n"
        assert "Fresh app v0.1.0 (dev)" in res.stderr

        # Changing build script cfg output invalidates the fingerprint.
        (app / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=other_cfg"); }\n'
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "other\n"
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        (app / "build.rs").write_text(
            'fn main() { println!("cargo::warning=no cfg now"); }\n'
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\n"
        assert "warning: app: no cfg now" in res.stderr

        # build = false disables an existing build.rs.
        (app / "cfabric.toml").write_text(manifest + "build = false\n")
        (app / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=from_build"); }\n'
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\n"
        assert "warning:" not in res.stderr

        # Explicit build script paths.
        (app / "tools").mkdir()
        (app / "tools" / "gen.rs").write_text(
            'fn main() { println!("cargo::rustc-cfg=other_cfg"); }\n'
        )
        (app / "cfabric.toml").write_text(
            manifest + 'build = "tools/gen.rs"\n'
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "other\n"

        # Compile and runtime failures surface as errors.
        (app / "cfabric.toml").write_text(manifest + 'build = "bad.rs"\n')
        (app / "bad.rs").write_text("not rust\n")
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "failed to compile build script" in res.stderr
        (app / "cfabric.toml").write_text(manifest)
        (app / "build.rs").write_text("fn main() -> i32 { 7 }\n")
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "build script for package 'app' failed (exit 7)" in res.stderr

        # Build scripts run for path dependencies as well.
        lib = tmp / "genlib"
        write_lib(
            lib,
            "genlib",
            '#[cfg(dep_cfg)]\n'
            "pub fn value() -> i32 { 40 }\n"
            '#[cfg(not(dep_cfg))]\n'
            "pub fn value() -> i32 { 1 }\n",
        )
        (lib / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=dep_cfg"); }\n'
        )
        dep_app = tmp / "dep_app"
        write_app(
            dep_app,
            "dep_app",
            'fn main() -> i32 { println!("{}", genlib::value()); 0 }\n',
            deps='\n[dependencies]\ngenlib = { path = "../genlib" }\n',
        )
        res = run(["run"], cwd=dep_app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "40\n"


def test_build_script_cache_and_rerun_directives():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "watched.txt").write_text("one\n")
        (tmp / "assets").mkdir()
        (tmp / "assets" / "data.txt").write_text("a\n")

        app = tmp / "app"
        write_project(
            app,
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source=(
                '#[cfg(build_ok)]\n'
                'fn main() -> i32 { println!("ok"); 0 }\n'
                '#[cfg(not(build_ok))]\n'
                'fn main() -> i32 { println!("off"); 0 }\n'
            ),
        )
        (app / "build.rs").write_text(
            "fn main() {\n"
            '    println!("cargo:warning=script ran");\n'
            '    println!("cargo:rustc-cfg=build_ok");\n'
            '    println!("cargo:rerun-if-changed=../watched.txt");\n'
            '    println!("cargo:rerun-if-changed=../assets");\n'
            '    println!("cargo:rerun-if-env-changed=CFPKG_TEST_ENV");\n'
            "}\n"
        )

        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        assert "warning: app: script ran" in res.stderr
        assert list((app / "target" / "cfg" / "build").glob("*/build"))

        # Cached build script does not rerun and does not replay warnings.
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Fresh app v0.1.0 (dev)" in res.stderr
        assert "script ran" not in res.stderr

        # Watched file changes rerun the script, even if the package is fresh.
        (tmp / "watched.txt").write_text("two\n")
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "warning: app: script ran" in res.stderr
        assert "Fresh app v0.1.0 (dev)" in res.stderr
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "script ran" not in res.stderr

        # Watched directory changes also rerun the script.
        (tmp / "assets" / "data.txt").write_text("b\n")
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "warning: app: script ran" in res.stderr
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "script ran" not in res.stderr

        # Changes to unrelated package files rebuild the package but do not
        # rerun the script once rerun-if-changed directives are present.
        (app / "src" / "main.rs").write_text(
            '#[cfg(build_ok)]\n'
            'fn main() -> i32 { println!("ok!"); 0 }\n'
            '#[cfg(not(build_ok))]\n'
            'fn main() -> i32 { println!("off"); 0 }\n'
        )
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        assert "script ran" not in res.stderr
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "script ran" not in res.stderr

        # rerun-if-env-changed tracks exact environment values.
        env = os.environ.copy()
        env.pop("CFPKG_TEST_ENV", None)
        res = run(["build"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert "script ran" not in res.stderr
        env1 = env.copy()
        env1["CFPKG_TEST_ENV"] = "one"
        res = run(["build"], cwd=app, env=env1)
        assert res.returncode == 0, res.stderr
        assert "warning: app: script ran" in res.stderr
        res = run(["build"], cwd=app, env=env1)
        assert res.returncode == 0, res.stderr
        assert "script ran" not in res.stderr
        env2 = env.copy()
        env2["CFPKG_TEST_ENV"] = "two"
        res = run(["build"], cwd=app, env=env2)
        assert res.returncode == 0, res.stderr
        assert "warning: app: script ran" in res.stderr

        # Without rerun directives, any package tree change reruns the script.
        plain = tmp / "plain"
        write_project(
            plain,
            "[package]\n"
            'name = "plain"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source=(
                '#[cfg(from_build)]\n'
                'fn main() -> i32 { println!("on"); 0 }\n'
                '#[cfg(not(from_build))]\n'
                'fn main() -> i32 { println!("off"); 0 }\n'
            ),
        )
        (plain / "build.rs").write_text(
            "fn main() {\n"
            '    println!("cargo:warning=plain ran");\n'
            '    println!("cargo:rustc-cfg=from_build");\n'
            "}\n"
        )
        res = run(["build"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert "warning: plain: plain ran" in res.stderr
        res = run(["build"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert "plain ran" not in res.stderr
        (plain / "src" / "main.rs").write_text(
            '#[cfg(from_build)]\n'
            'fn main() -> i32 { println!("on!"); 0 }\n'
            '#[cfg(not(from_build))]\n'
            'fn main() -> i32 { println!("off"); 0 }\n'
        )
        res = run(["build"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert "warning: plain: plain ran" in res.stderr
        res = run(["build"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert "plain ran" not in res.stderr

        # A failed script does not poison the cache; fixing it works again.
        (plain / "build.rs").write_text("fn main() -> i32 { 5 }\n")
        res = run(["build"], cwd=plain)
        assert res.returncode != 0
        assert "failed (exit 5)" in res.stderr
        (plain / "build.rs").write_text(
            "fn main() {\n"
            '    println!("cargo:warning=recovered");\n'
            '    println!("cargo:rustc-cfg=from_build");\n'
            "}\n"
        )
        res = run(["build"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert "warning: plain: recovered" in res.stderr


def test_import_cargo_build_scripts():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)

        auto = tmp / "auto"
        (auto / "src").mkdir(parents=True)
        (auto / "Cargo.toml").write_text(
            "[package]\n"
            'name = "auto"\n'
            'version = "0.1.0"\n'
        )
        (auto / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=from_build"); }\n'
        )
        (auto / "src" / "main.rs").write_text(
            '#[cfg(from_build)]\n'
            'fn main() -> i32 { println!("from"); 0 }\n'
            '#[cfg(not(from_build))]\n'
            'fn main() -> i32 { println!("off"); 0 }\n'
        )
        res = run(["import", "cargo"], cwd=auto)
        assert res.returncode == 0, res.stderr
        auto_manifest = (auto / "cfpkg.toml").read_text()
        assert "build =" not in auto_manifest
        res = run(["run"], cwd=auto)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "from\n"

        custom = tmp / "custom"
        (custom / "src").mkdir(parents=True)
        (custom / "tools").mkdir()
        (custom / "Cargo.toml").write_text(
            "[package]\n"
            'name = "custom"\n'
            'version = "0.1.0"\n'
            'build = "tools/gen.rs"\n'
        )
        (custom / "tools" / "gen.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=custom_cfg"); }\n'
        )
        (custom / "src" / "main.rs").write_text(
            '#[cfg(custom_cfg)]\n'
            'fn main() -> i32 { println!("custom"); 0 }\n'
            '#[cfg(not(custom_cfg))]\n'
            'fn main() -> i32 { println!("off"); 0 }\n'
        )
        res = run(["import", "cargo"], cwd=custom)
        assert res.returncode == 0, res.stderr
        manifest = (custom / "cfpkg.toml").read_text()
        assert 'build = "tools/gen.rs"' in manifest
        res = run(["run"], cwd=custom)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "custom\n"

        disabled = tmp / "disabled"
        (disabled / "src").mkdir(parents=True)
        (disabled / "Cargo.toml").write_text(
            "[package]\n"
            'name = "disabled"\n'
            'version = "0.1.0"\n'
            "build = false\n"
        )
        (disabled / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=from_build"); }\n'
        )
        (disabled / "src" / "main.rs").write_text(
            '#[cfg(from_build)]\n'
            'fn main() -> i32 { println!("from"); 0 }\n'
            '#[cfg(not(from_build))]\n'
            'fn main() -> i32 { println!("off"); 0 }\n'
        )
        res = run(["import", "cargo"], cwd=disabled)
        assert res.returncode == 0, res.stderr
        manifest = (disabled / "cfpkg.toml").read_text()
        assert "build = false" in manifest
        res = run(["run"], cwd=disabled)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "off\n"


def test_weak_dependency_features():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        lib = tmp / "featlib"
        write_lib(
            lib,
            "featlib",
            '#[cfg(feature = "magic")]\n'
            "pub fn value() -> i32 { 42 }\n"
            '#[cfg(not(feature = "magic"))]\n'
            "pub fn value() -> i32 { 1 }\n",
            deps='\n[features]\nmagic = []\n',
        )

        # Weak reference on a non-optional dependency applies its feature.
        plain = tmp / "plain"
        write_app(
            plain,
            "plain",
            'fn main() -> i32 { println!("{}", featlib::value()); 0 }\n',
            deps=(
                "\n[dependencies]\n"
                'featlib = { path = "../featlib", default-features = false }\n'
                "\n[features]\n"
                'default = ["boost"]\n'
                'boost = ["featlib?/magic"]\n'
            ),
        )
        res = run(["run"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "--no-default-features"], cwd=plain)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "1\n"

        # A weak reference does not activate an optional dependency by itself.
        optional = tmp / "optional"
        write_app(
            optional,
            "optional",
            '#[cfg(feature = "with-lib")]\n'
            'fn main() -> i32 { println!("{}", featlib::value()); 0 }\n'
            '#[cfg(not(feature = "with-lib"))]\n'
            'fn main() -> i32 { println!("none"); 0 }\n',
            deps=(
                "\n[dependencies]\n"
                'featlib = { path = "../featlib", optional = true, '
                'default-features = false }\n'
                "\n[features]\n"
                'default = ["with-lib"]\n'
                'with-lib = ["dep:featlib", "featlib?/magic"]\n'
                'boost = ["featlib?/magic"]\n'
            ),
        )
        res = run(["run"], cwd=optional)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        res = run(["run", "--no-default-features", "--features", "boost"],
                  cwd=optional)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\n"
        graph = (optional / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate featlib " not in graph
        res = run(["run", "--no-default-features", "--features",
                   "boost,with-lib"], cwd=optional)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"


def test_workspace_default_members():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "cfabric.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
            'default-members = ["crates/app1"]\n'
        )
        core = tmp / "crates" / "core"
        write_lib(core, "core", "pub fn base() -> i32 { 10 }\n")
        app1 = tmp / "crates" / "app1"
        write_app(
            app1,
            "app1",
            "use core::base;\n"
            'fn main() -> i32 { println!("{}", base() + 1); 0 }\n',
            deps='\n[dependencies]\ncore = { path = "../core" }\n',
        )
        app2 = tmp / "crates" / "app2"
        write_app(
            app2,
            "app2",
            "use core::base;\n"
            'fn main() -> i32 { println!("{}", base() + 2); 0 }\n',
            deps='\n[dependencies]\ncore = { path = "../core" }\n',
        )

        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        bin1 = tmp / "target" / "host" / "dev" / "bin" / "app1"
        bin2 = tmp / "target" / "host" / "dev" / "bin" / "app2"
        assert bin1.is_file()
        assert not bin2.exists()
        assert "Compiling app1 v0.1.0 (dev)" in res.stderr
        assert "app2" not in res.stderr
        lock = (tmp / "cfpkg.lock").read_text()
        for name in ('"app1"', '"app2"', '"core"'):
            assert f"name = {name}" in lock

        res = run(["run"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "11\n"

        res = run(["check"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1" in res.stderr
        assert "app2" not in res.stderr

        res = run(["build", "--workspace"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert bin1.is_file() and bin2.is_file()
        assert "app2" in res.stderr

        res = run(["check", "--workspace"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1" in res.stderr and "app2" in res.stderr
        assert "core" in res.stderr

        # Running from a member still builds that member, while --workspace
        # selects the whole workspace.
        run(["clean"], cwd=tmp)
        res = run(["build"], cwd=app2)
        assert res.returncode == 0, res.stderr
        assert bin2.is_file() and not bin1.exists()
        run(["clean"], cwd=tmp)
        res = run(["build", "--workspace"], cwd=app2)
        assert res.returncode == 0, res.stderr
        assert bin1.is_file() and bin2.is_file()

        res = run(["build", "--bin", "app2"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app2" in res.stderr

        res = run(["metadata"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        meta = json.loads(res.stdout)
        assert len(meta["workspace_members"]) == 3

        res = run(["tree"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1 v0.1.0 " in res.stdout
        assert "app2 v0.1.0 " not in res.stdout
        res = run(["tree", "--workspace"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "app1 v0.1.0 " in res.stdout
        assert "app2 v0.1.0 " in res.stdout


def test_import_cargo_target_specific_deps_and_default_members():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "Cargo.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
            'default-members = ["crates/app"]\n'
        )
        base = tmp / "crates" / "base"
        (base / "src").mkdir(parents=True)
        (base / "Cargo.toml").write_text(
            "[package]\n"
            'name = "base"\n'
            'version = "0.1.0"\n'
            "\n"
            "[features]\n"
            "magic = []\n"
        )
        (base / "src" / "lib.rs").write_text(
            '#[cfg(feature = "magic")]\n'
            "pub fn value() -> i32 { 40 }\n"
            '#[cfg(not(feature = "magic"))]\n'
            "pub fn value() -> i32 { 1 }\n"
        )
        app = tmp / "crates" / "app"
        (app / "src").mkdir(parents=True)
        (app / "Cargo.toml").write_text(
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            "\n"
            "[target.'cfg(any(unix, windows))'.dependencies]\n"
            'base = { path = "../base" }\n'
            "\n"
            "[target.'cfg(all())'.dependencies]\n"
            'base = { path = "../base" }\n'
            "\n"
            "[target.'cfg(any())'.dependencies]\n"
            'inactive = { path = "../inactive" }\n'
            "\n"
            "[features]\n"
            'default = ["boost"]\n'
            'boost = ["base?/magic"]\n'
        )
        (app / "src" / "main.rs").write_text(
            "use base::value;\n"
            'fn main() -> i32 { println!("{}", value() + 2); 0 }\n'
        )
        res = run(["import", "cargo", "--workspace"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert "applied unconditionally" not in res.stderr
        assert "ignoring duplicate target-specific dependency 'base'" in res.stderr
        root = (tmp / "cfpkg.toml").read_text()
        assert 'default-members = ["crates/app"]' in root
        app_manifest = (app / "cfpkg.toml").read_text()
        assert "inactive" not in app_manifest
        assert 'base = { path = "../base" }' in app_manifest
        assert app_manifest.count("base = {") == 1
        assert 'boost = ["base?/magic"]' in app_manifest

        res = run(["build"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert (tmp / "target" / "host" / "dev" / "bin" / "app").is_file()
        res = run(["run"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"


def test_dist():
    import hashlib

    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        write_project(root, simple_manifest())
        (root / "helper script").write_text("#!/bin/sh\n")
        (root / "helper script").chmod(0o755)
        (root / "Makefile").write_text("all:\n\t@true\n")
        (root / "build").mkdir()
        (root / "build/output.o").touch()
        (root / ".env").touch()
        expected = ["demo-0.1.0/" + p for p in ("Makefile", "cfabric.toml", "helper script", "src/main.rs")]
        archive = root / "target/dist/demo-0.1.0.tar.gz"
        listing = run(["dist", "--list"], cwd=root)
        assert listing.returncode == 0 and listing.stdout.splitlines() == expected, listing
        assert not archive.exists()
        for git in (False, True):
            if git:
                if not shutil.which("git"):
                    break
                subprocess.run(["git", "init", "-q"], cwd=root, check=True)
                subprocess.run(["git", "add", "Makefile", "cfabric.toml", "helper script", "src"],
                               cwd=root, check=True)
                (root / "untracked").touch()
            result = run(["dist"], cwd=root / "src")
            assert result.returncode == 0, result
            data = archive.read_bytes()
            digest = hashlib.sha256(data).hexdigest()
            assert Path(str(archive) + ".sha256").read_text() == f"{digest}  {archive.name}\n"
            with tarfile.open(archive, "r:gz") as tar:
                assert tar.getnames() == expected
                assert tar.getmember(expected[2]).mode == 0o755
                assert all(item.mtime == item.uid == item.gid == 0 for item in tar)
            (root / "src/main.rs").touch()
            assert run(["dist"], cwd=root).returncode == 0
            assert data == archive.read_bytes()
        dest = root / "custom release.tar"
        assert run(["dist", "-o", str(dest)], cwd=root).returncode == 0
        with tarfile.open(dest, "r:") as tar:
            assert tar.getnames() == expected


def test_distcheck():
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        write_project(root, simple_manifest(extra='toolchain = "cc"\n').replace('"rust"', '"c"')
                      + '[task.test]\ncommand = "{out}/bin/demo"\n', None)
        src = root / "src/main.c"
        src.write_text("int main(void) { return 0; }\n")
        result = run(["distcheck", "--test", "-j2"], cwd=root)
        assert result.returncode == 0 and "Verified demo-0.1.0" in result.stdout, result
        assert not (root / "target/host").exists()
        src.write_text('int main(void) { return 1; }\n')
        result = run(["distcheck", "--test"], cwd=root)
        assert result.returncode and "distcheck failed" in result.stderr, result
        src.write_text('#include "missing.h"\n')
        result = run(["distcheck"], cwd=root)
        assert result.returncode and "distcheck failed" in result.stderr, result


def test_package_archive():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_project(
            app,
            "# package fixture\n"
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source='fn main() -> i32 { println!("packaged"); 0 }\n',
        )
        (app / "README.md").write_text("hello\n")
        (app / "src" / "nested").mkdir()
        (app / "src" / "nested" / "data.txt").write_text("data\n")
        (app / ".keep").write_text("keep\n")
        res = run(["build"], cwd=app)
        assert res.returncode == 0, res.stderr

        res = run(["package", "--list"], cwd=app)
        assert res.returncode == 0, res.stderr
        listed = set(res.stdout.splitlines())
        assert listed == {
            "cfabric.toml", "README.md", ".keep",
            "src/main.rs", "src/nested/data.txt",
        }
        archive = app / "target" / "package" / "app-0.1.0.tar"
        assert not archive.exists()

        res = run(["package"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Packaged app v0.1.0 to " in res.stdout
        assert archive.is_file()
        with tarfile.open(archive, "r:") as tar:
            names = set(tar.getnames())
            files = {m.name for m in tar.getmembers() if m.isfile()}
            assert files == {
                "cfabric.toml", "README.md", ".keep",
                "src/main.rs", "src/nested/data.txt",
            }
            assert not any(name.startswith("target") for name in names)
            assert "cfpkg.lock" not in names

        # Archives are deterministic and parent directories are created.
        custom = tmp / "out" / "deep" / "custom.tar"
        res = run(["package", "--output", str(custom)], cwd=app)
        assert res.returncode == 0, res.stderr
        assert custom.is_file()
        assert custom.read_bytes() == archive.read_bytes()

        # The archive contains everything needed to build the package.
        extracted = tmp / "extracted"
        extracted.mkdir()
        with tarfile.open(archive, "r:") as tar:
            tar.extractall(extracted)
        res = run(["run"], cwd=extracted)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "packaged\n"

        # transitive path dependencies are vendored and manifests rewritten
        core = tmp / "core"
        base = tmp / "base"
        write_lib(core, "core", "pub fn two() -> i32 { 2 }\n")
        write_lib(
            base, "base", "pub fn value() -> i32 { core::two() + 1 }\n",
            deps='\n[dependencies]\ncore = { path = "../core" }\n',
        )
        write_app(
            app,
            "app",
            'fn main() -> i32 { println!("{}", base::value()); 0 }\n',
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        res = run(["package", "--verify"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "Verified" in res.stdout
        with tarfile.open(archive, "r:") as tar:
            names = set(tar.getnames())
            assert "vendor/base/cfabric.toml" in names
            assert "vendor/base/src/lib.rs" in names
            assert "vendor/core/cfabric.toml" in names
            assert "vendor/core/src/lib.rs" in names
        extracted_deps = tmp / "extracted_deps"
        extracted_deps.mkdir()
        with tarfile.open(archive, "r:") as tar:
            tar.extractall(extracted_deps)
            manifest_text = tar.extractfile("cfabric.toml").read().decode()
            base_text = tar.extractfile("vendor/base/cfabric.toml").read().decode()
        assert 'base = { path = "vendor/base" }' in manifest_text
        assert 'core = { path = "../core" }' in base_text
        res = run(["run"], cwd=extracted_deps)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "3\n"
        dep_prefix = tmp / "dep-prefix"
        res = run(["install", "--root", str(dep_prefix)], cwd=extracted_deps)
        assert res.returncode == 0, res.stderr
        installed_dep = subprocess.run(
            [str(dep_prefix / "bin" / "app")], capture_output=True, text=True)
        assert installed_dep.returncode == 0
        assert installed_dep.stdout == "3\n"

        res = run(["package", "--bad-option"], cwd=app)
        assert res.returncode == 2
        assert "unknown option" in res.stderr


def test_package_workspace():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        ws = tmp / "ws"
        ext = tmp / "ext" / "core"
        write_lib(ext, "core", "pub fn two() -> i32 { 2 }\n")
        write_lib(
            ws / "crates" / "base", "base",
            "pub fn value() -> i32 { core::two() + 1 }\n",
            deps='\n[dependencies]\ncore = { path = "../../../ext/core" }\n',
        )
        write_app(
            ws / "crates" / "app", "app",
            'fn main() -> i32 { println!("{}", base::value()); 0 }\n',
            deps='\n[dependencies]\nbase = { path = "../base" }\n',
        )
        write_project(ws, "[workspace]\nmembers = [\"crates/*\"]\n"
                          "default-members = [\"crates/app\"]\n", None)
        placeholder = ws / "src" / "main.rs"
        if placeholder.exists():
            placeholder.unlink()
        archive = ws / "target" / "package" / "ws-workspace.tar"
        res = run(["package", "--verify"], cwd=ws)
        assert res.returncode == 0, res.stderr
        assert "Packaged workspace ws" in res.stdout
        assert "Verified" in res.stdout
        assert archive.is_file()
        with tarfile.open(archive, "r:") as tar:
            names = set(tar.getnames())
            assert "cfabric.toml" in names
            assert "crates/app/cfabric.toml" in names
            assert "crates/base/cfabric.toml" in names
            assert "vendor/core/cfabric.toml" in names
        extracted = tmp / "extracted_ws"
        extracted.mkdir()
        with tarfile.open(archive, "r:") as tar:
            tar.extractall(extracted)
            base_text = tar.extractfile("crates/base/cfabric.toml").read().decode()
        assert 'core = { path = "../../vendor/core" }' in base_text
        res = run(["run", "-p", "app"], cwd=extracted)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "3\n"

def test_install_command():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_project(
            app,
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source='fn main() -> i32 { println!("installed-ok"); 0 }\n',
        )
        prefix = tmp / "prefix"
        res = run(["install", "--root", str(prefix)], cwd=app)
        assert res.returncode == 0, res.stderr
        installed = prefix / "bin" / "app"
        assert installed.is_file()
        assert os.access(installed, os.X_OK)
        assert "Installed app to " in res.stdout
        assert (app / "target" / "host" / "release" / "bin" / "app").is_file()
        direct = subprocess.run([str(installed)], capture_output=True, text=True)
        assert direct.returncode == 0
        assert direct.stdout == "installed-ok\n"

        dev_prefix = tmp / "dev-prefix"
        res = run(["install", "--root", str(dev_prefix), "--profile", "dev"],
                  cwd=app)
        assert res.returncode == 0, res.stderr
        assert (dev_prefix / "bin" / "app").is_file()
        assert (app / "target" / "host" / "dev" / "bin" / "app").is_file()

        # Multiple binaries: --bin selects one, default installs all.
        multi = tmp / "multi"
        write_project(
            multi,
            "[package]\n"
            'name = "multi"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n'
            "\n"
            "[[bin]]\n"
            'name = "one"\n'
            'path = "src/one.rs"\n'
            "\n"
            "[[bin]]\n"
            'name = "two"\n'
            'path = "src/two.rs"\n',
            source=None,
        )
        (multi / "src" / "one.rs").write_text(
            'fn main() -> i32 { println!("one"); 0 }\n'
        )
        (multi / "src" / "two.rs").write_text(
            'fn main() -> i32 { println!("two"); 0 }\n'
        )
        one_prefix = tmp / "one-prefix"
        res = run(["install", "--root", str(one_prefix), "--bin", "one"],
                  cwd=multi)
        assert res.returncode == 0, res.stderr
        assert (one_prefix / "bin" / "one").is_file()
        assert not (one_prefix / "bin" / "two").exists()
        all_prefix = tmp / "all-prefix"
        res = run(["install", "--root", str(all_prefix)], cwd=multi)
        assert res.returncode == 0, res.stderr
        assert (all_prefix / "bin" / "one").is_file()
        assert (all_prefix / "bin" / "two").is_file()
        direct = subprocess.run([str(all_prefix / "bin" / "two")],
                                capture_output=True, text=True)
        assert direct.returncode == 0
        assert direct.stdout == "two\n"

        lib = tmp / "lib"
        write_lib(lib, "lib", "pub fn value() -> i32 { 1 }\n")
        res = run(["install", "--root", str(tmp / "lib-prefix")], cwd=lib)
        assert res.returncode != 0
        assert "has no binary targets to install" in res.stderr
        res = run(["install", "--root", str(tmp / "lib-prefix"), "--lib"],
                  cwd=lib)
        assert res.returncode == 0, res.stderr
        installed_lib = tmp / "lib-prefix" / "lib" / "liblib.o"
        assert installed_lib.is_file()
        installed_meta = tmp / "lib-prefix" / "lib" / "liblib.o.cfrmeta"
        assert installed_meta.is_file()
        meta_text = installed_meta.read_text()
        assert meta_text.startswith("cfrmeta 1\ncrate lib\n")
        ws_single = tmp / "ws-single-prefix"
        res = run(["install", "--workspace", "--root", str(ws_single)], cwd=app)
        assert res.returncode == 0, res.stderr
        assert (ws_single / "bin" / "app").is_file()
        res = run(["install", "--root"], cwd=app)
        assert res.returncode == 2
        assert "--root requires a directory" in res.stderr
        res = run(["install", "--bad-option"], cwd=app)
        assert res.returncode == 2
        assert "unknown option" in res.stderr


def test_env_macro_and_rustc_env():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_project(
            app,
            "[package]\n"
            'name = "app"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source=(
                "fn main() -> i32 {\n"
                '    if env!("GREETING") == "hello world" {\n'
                '        println!("match");\n'
                "    } else {\n"
                '        println!("mismatch");\n'
                "    }\n"
                "    0\n"
                "}\n"
            ),
        )
        (app / "build.rs").write_text(
            "fn main() {\n"
            '    println!("cargo:rustc-env=GREETING=hello world");\n'
            '    println!("cargo:warning=env script");\n'
            "}\n"
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "match\n"
        assert "warning: app: env script" in res.stderr
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "match\n"
        assert "Fresh app v0.1.0 (dev)" in res.stderr
        assert "env script" not in res.stderr

        # Changing rustc-env value invalidates the build fingerprint.
        (app / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-env=GREETING=other"); }\n'
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "mismatch\n"
        assert "Compiling app v0.1.0 (dev)" in res.stderr

        # env! reads the process environment during compilation as well.
        external = tmp / "external"
        write_project(
            external,
            "[package]\n"
            'name = "external"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source=(
                "fn main() -> i32 {\n"
                '    if env!("EXTERNAL_VALUE") == "xyz" {\n'
                '        println!("ext");\n'
                "    } else {\n"
                '        println!("no");\n'
                "    }\n"
                "    0\n"
                "}\n"
            ),
        )
        env = os.environ.copy()
        env.pop("EXTERNAL_VALUE", None)
        env["EXTERNAL_VALUE"] = "xyz"
        res = run(["run"], cwd=external, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "ext\n"
        # The same value stays cached.
        res = run(["run"], cwd=external, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "ext\n"
        assert "Fresh external v0.1.0 (dev)" in res.stderr
        # Changing the referenced process environment invalidates the build.
        env_changed = env.copy()
        env_changed["EXTERNAL_VALUE"] = "abc"
        res = run(["run"], cwd=external, env=env_changed)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "no\n"
        assert "Compiling external v0.1.0 (dev)" in res.stderr
        res = run(["run"], cwd=external, env=env_changed)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "no\n"
        assert "Fresh external v0.1.0 (dev)" in res.stderr
        # Check mode records the same environment dependency.
        res = run(["check"], cwd=external, env=env_changed)
        assert res.returncode == 0, res.stderr
        res = run(["check"], cwd=external, env=env_changed)
        assert res.returncode == 0 and "Fresh" in res.stderr, res.stderr
        res = run(["check"], cwd=external, env=env)
        assert res.returncode == 0 and "Checking external" in res.stderr, res.stderr
        env.pop("EXTERNAL_VALUE", None)
        run(["clean"], cwd=external)
        res = run(["build"], cwd=external, env=env)
        assert res.returncode != 0
        assert "environment variable 'EXTERNAL_VALUE' is not defined" in res.stderr

        # option_env! produces a real Option<&str> and also tracks changes
        # between unset and set states.
        opt = tmp / "opt"
        write_project(
            opt,
            "[package]\n"
            'name = "opt"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            'kind = "bin"\n',
            source=(
                "fn show(x: Option<&str>) -> String {\n"
                "    match x {\n"
                '        Some(v) => format!("some {}", v),\n'
                '        None => "none".to_string(),\n'
                "    }\n"
                "}\n"
                "fn main() {\n"
                '    let direct = option_env!("OPT_VALUE");\n'
                '    assert_eq!(direct, option_env!("OPT_VALUE"));\n'
                '    println!("{}", show(direct));\n'
                '    println!("{}", direct.unwrap_or("fallback"));\n'
                "    0\n"
                "}\n"
            ),
        )
        opt_env = os.environ.copy()
        opt_env.pop("OPT_VALUE", None)
        res = run(["run"], cwd=opt, env=opt_env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\nfallback\n"
        res = run(["run"], cwd=opt, env=opt_env)
        assert res.returncode == 0 and "Fresh opt" in res.stderr, res.stderr
        opt_env["OPT_VALUE"] = "hi"
        res = run(["run"], cwd=opt, env=opt_env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "some hi\nhi\n"
        assert "Compiling opt" in res.stderr
        opt_env.pop("OPT_VALUE", None)
        res = run(["run"], cwd=opt, env=opt_env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "none\nfallback\n"
        assert "Compiling opt" in res.stderr

        # Dependency build-script rustc-env values are available too.
        lib = tmp / "envlib"
        write_lib(
            lib,
            "envlib",
            "pub fn value() -> i32 {\n"
            '    if env!("DEP_VALUE") == "40" { 40 } else { 1 }\n'
            "}\n",
        )
        (lib / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-env=DEP_VALUE=40"); }\n'
        )
        dep_app = tmp / "dep_app"
        write_app(
            dep_app,
            "dep_app",
            'fn main() -> i32 { println!("{}", envlib::value()); 0 }\n',
            deps='\n[dependencies]\nenvlib = { path = "../envlib" }\n',
        )
        res = run(["run"], cwd=dep_app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "40\n"

        # External env! dependencies from a dependency crate invalidate the
        # per-crate object cache (split-object builds) and top-level build.
        extlib = tmp / "extlib"
        write_lib(
            extlib,
            "extlib",
            "pub fn value() -> i32 {\n"
            '    if env!("LIB_VALUE") == "7" { 7 } else { 8 }\n'
            "}\n",
        )
        ext_app = tmp / "ext_app"
        write_app(
            ext_app,
            "ext_app",
            'fn main() -> i32 { println!("{}", extlib::value()); 0 }\n',
            deps='\n[dependencies]\nextlib = { path = "../extlib" }\n',
        )
        lib_env = os.environ.copy()
        lib_env.pop("LIB_VALUE", None)
        lib_env["LIB_VALUE"] = "7"
        res = run(["run"], cwd=ext_app, env=lib_env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"
        res = run(["run"], cwd=ext_app, env=lib_env)
        assert res.returncode == 0 and "Fresh ext_app" in res.stderr, res.stderr
        lib_env["LIB_VALUE"] = "8"
        res = run(["run"], cwd=ext_app, env=lib_env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "8\n"
        assert "Compiling ext_app" in res.stderr

        # Build-script env vars (OUT_DIR, CARGO_PKG_NAME, etc.) must not leak
        # into cfabric compilation after the build script finishes.
        leak_app = tmp / "leak_app"
        write_app(
            leak_app,
            "leak_app",
            'fn main() -> i32 { println!("{}", env!("CARGO_PKG_NAME")); 0 }\n',
        )
        (leak_app / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-env=LEAK_CHECK=ok"); }\n'
        )
        leak_env = os.environ.copy()
        for var in ("OUT_DIR", "CARGO_MANIFEST_DIR", "CARGO_PKG_NAME",
                    "CARGO_PKG_VERSION", "PROFILE", "DEBUG", "OPT_LEVEL",
                    "TARGET", "HOST"):
            leak_env.pop(var, None)
        res = run(["build"], cwd=leak_app, env=leak_env)
        assert res.returncode != 0, "CARGO_PKG_NAME leaked from build script"
        assert "environment variable 'CARGO_PKG_NAME' is not defined" in res.stderr

        # Duplicate rustc-env directives must unwind cleanly without corrupting
        # subsequent targets in the same workspace invocation.
        ws = tmp / "dup_ws"
        (ws / "crates" / "first" / "src").mkdir(parents=True)
        (ws / "crates" / "second" / "src").mkdir(parents=True)
        (ws / "cfabric.toml").write_text(
            '[workspace]\nmembers = ["crates/first", "crates/second"]\n'
        )
        (ws / "crates" / "first" / "cfabric.toml").write_text(
            '[package]\nname = "first"\nversion = "0.1.0"\n'
            'language = "rust"\nkind = "bin"\n'
        )
        (ws / "crates" / "first" / "build.rs").write_text(
            'fn main() {\n'
            '    println!("cargo:rustc-env=DUP_KEY=one");\n'
            '    println!("cargo:rustc-env=DUP_KEY=two");\n'
            '}\n'
        )
        (ws / "crates" / "first" / "src" / "main.rs").write_text(
            'fn main() -> i32 {\n'
            '    if env!("DUP_KEY") == "two" { println!("two"); } else { println!("bad"); }\n'
            '    0\n'
            '}\n'
        )
        (ws / "crates" / "second" / "cfabric.toml").write_text(
            '[package]\nname = "second"\nversion = "0.1.0"\n'
            'language = "rust"\nkind = "bin"\n'
        )
        (ws / "crates" / "second" / "src" / "main.rs").write_text(
            'fn main() -> i32 {\n'
            '    if env!("DUP_KEY") == "orig" { println!("orig"); } else { println!("bad"); }\n'
            '    0\n'
            '}\n'
        )
        dup_env = os.environ.copy()
        dup_env["DUP_KEY"] = "orig"
        res = run(["build", "--workspace"], cwd=ws, env=dup_env)
        assert res.returncode == 0, res.stderr
        r1 = run(["run", "-p", "first"], cwd=ws, env=dup_env)
        assert r1.returncode == 0 and r1.stdout == "two\n", r1.stdout + r1.stderr
        r2 = run(["run", "-p", "second"], cwd=ws, env=dup_env)
        assert r2.returncode == 0 and r2.stdout == "orig\n", r2.stdout + r2.stderr


def test_import_cargo_basic():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        lib = tmp / "lib"
        (lib / "src").mkdir(parents=True)
        lib_cargo = (
            "[package]\n"
            'name = "shared"\n'
            'version = "0.1.0"\n'
            'edition = "2021"\n'
            "\n"
            "[lib]\n"
            'path = "src/lib.rs"\n'
        )
        (lib / "Cargo.toml").write_text(lib_cargo)
        (lib / "src" / "lib.rs").write_text("pub fn value() -> i32 { 40 }\n")

        app = tmp / "app"
        (app / "src").mkdir(parents=True)
        app_cargo = (
            "[package]\n"
            'name = "demo-app"\n'
            'version = "0.2.0"\n'
            'edition = "2021"\n'
            "\n"
            "[dependencies]\n"
            'shared = { path = "../lib", version = "0.1.0" }\n'
            "\n"
            "[dev-dependencies]\n"
            'shared = { path = "../lib" }\n'
            "\n"
            "[features]\n"
            'default = ["extra"]\n'
            "extra = []\n"
            "\n"
            "[profile.dev]\n"
            "debug = true\n"
        )
        (app / "Cargo.toml").write_text(app_cargo)
        main_rs = (
            "use shared::value;\n"
            'fn main() -> i32 { println!("{}", value() + 2); 0 }\n'
        )
        (app / "src" / "main.rs").write_text(main_rs)

        res = run(["import", "cargo", "--dry-run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "===" in res.stdout
        assert '[package]' in res.stdout
        assert 'name = "demo-app"' in res.stdout
        assert 'version = "0.2.0"' in res.stdout
        assert 'kind = "bin"' in res.stdout
        assert '[[bin]]' in res.stdout
        assert 'path = "src/main.rs"' in res.stdout
        assert 'shared = { path = "../lib" }' in res.stdout
        assert "[dev-dependencies]" in res.stdout
        assert "[features]" in res.stdout
        assert "[profile.dev]" in res.stdout
        assert "debug = true" in res.stdout
        assert "ignored package.edition" in res.stderr
        assert "ignored version field for path dependency" in res.stderr
        assert not (app / "cfpkg.toml").exists()
        assert (app / "Cargo.toml").read_text() == app_cargo
        assert (app / "src" / "main.rs").read_text() == main_rs

        # Convert the library manifest explicitly and the app package.
        res = run(["import", "cargo"], cwd=lib)
        assert res.returncode == 0, res.stderr
        assert "Wrote " in res.stdout
        lib_cfabric = (lib / "cfpkg.toml").read_text()
        assert 'name = "shared"' in lib_cfabric
        assert 'kind = "lib"' in lib_cfabric
        assert '[lib]' in lib_cfabric
        assert 'path = "src/lib.rs"' in lib_cfabric
        assert (lib / "Cargo.toml").read_text() == lib_cargo

        res = run(["import", "cargo", "Cargo.toml"], cwd=app)
        assert res.returncode == 0, res.stderr
        manifest = (app / "cfpkg.toml").read_text()
        assert 'name = "demo-app"' in manifest
        assert "shared = { path = \"../lib\" }" in manifest

        # A forced import preserves the existing manifest name.
        (app / "cfpkg.toml").rename(app / "cfabric.toml")
        res = run(["import", "cargo"], cwd=app)
        assert res.returncode != 0
        assert "already exists (use --force to overwrite)" in res.stderr
        (app / "cfabric.toml").write_text("# stale")
        res = run(["import", "cargo", "--force", "Cargo.toml"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert not (app / "cfpkg.toml").exists()
        assert (app / "cfabric.toml").read_text() == manifest

        # The generated manifests are directly buildable and runnable.
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        # Error cases.
        res = run(["import", "cargo", "--bogus"], cwd=app)
        assert res.returncode == 2
        assert "unknown option '--bogus'" in res.stderr
        res = run(["import", "cargo", "one", "two"], cwd=app)
        assert res.returncode == 2
        assert "unexpected argument 'two'" in res.stderr
        res = run(["import", "cargo"], cwd=tmp)
        assert res.returncode != 0
        assert "could not find Cargo.toml" in res.stderr


def test_import_cargo_inherited_options():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "src").mkdir()
        (tmp / "child/src").mkdir(parents=True)
        (tmp / "child/src/lib.rs").touch()
        (tmp / "child/Cargo.toml").write_text('[package]\nname = "child"\nversion = "0.1.0"\n')
        (tmp / "src/lib.rs").touch()
        (tmp / "Cargo.toml").write_text("""
[package]
name = "app"
version = "0.1.0"
[workspace]
members = ["child"]
[workspace.dependencies]
foo = "1"
bar = { version = "2", default-features = false, features = [
    "a", # inherited
] }
[dependencies]
foo = { workspace = true, optional = true }
bar = { workspace = true, features = ["a", "b"] }
""")
        res = run(["import", "cargo", "--workspace"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        manifest = (tmp / "cfpkg.toml").read_text()
        assert 'foo = { version = "1", optional = true }' in manifest
        assert 'bar = { version = "2", default-features = false, features = ["a", "b"] }' in manifest


def test_import_cargo_workspace():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "Cargo.toml").write_text(
            "[workspace]\n"
            'members = ["crates/*"]\n'
            'exclude = ["crates/old"]\n'
            "\n"
            "[workspace.package]\n"
            'version = "0.3.0"\n'
            "\n"
            "[workspace.dependencies]\n"
            'shared = { path = "crates/shared" }\n'
        )
        shared = tmp / "crates" / "shared"
        app = tmp / "crates" / "app"
        old = tmp / "crates" / "old"
        for d in (shared, app, old):
            (d / "src").mkdir(parents=True)
        (shared / "Cargo.toml").write_text(
            "[package]\n"
            'name = "shared"\n'
            "version = { workspace = true }\n"
            "\n"
            "[lib]\n"
            'path = "src/lib.rs"\n'
        )
        (shared / "src" / "lib.rs").write_text("pub fn answer() -> i32 { 41 }\n")
        (app / "Cargo.toml").write_text(
            "[package]\n"
            'name = "app"\n'
            "version = { workspace = true }\n"
            "\n"
            "[dependencies]\n"
            "shared = { workspace = true }\n"
        )
        (app / "src" / "main.rs").write_text(
            "use shared::answer;\n"
            'fn main() -> i32 { println!("{}", answer() + 1); 0 }\n'
        )
        (old / "Cargo.toml").write_text(
            "[package]\n"
            'name = "old"\n'
            'version = "0.1.0"\n'
        )
        (old / "src" / "main.rs").write_text("fn main() -> i32 { 0 }\n")

        res = run(["import", "cargo", "--workspace"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        root = (tmp / "cfpkg.toml").read_text()
        assert "[workspace]" in root
        assert 'members = ["crates/*"]' in root
        assert 'exclude = ["crates/old"]' in root
        assert root.count("Generated by cfpkg import cargo") == 1
        assert (app / "cfpkg.toml").is_file()
        assert (shared / "cfpkg.toml").is_file()
        assert not (old / "cfpkg.toml").exists()
        app_manifest = (app / "cfpkg.toml").read_text()
        assert 'version = "0.3.0"' in app_manifest
        assert 'shared = { path = "../shared" }' in app_manifest
        shared_manifest = (shared / "cfpkg.toml").read_text()
        assert 'version = "0.3.0"' in shared_manifest
        assert 'kind = "lib"' in shared_manifest

        res = run(["run", "-p", "app"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        # Virtual workspace requires --workspace.
        for d in (app / "cfpkg.toml", shared / "cfpkg.toml"):
            d.unlink()
        (tmp / "cfpkg.toml").unlink()
        res = run(["import", "cargo"], cwd=tmp)
        assert res.returncode != 0
        assert "virtual Cargo workspace" in res.stderr
        assert "--workspace" in res.stderr


def test_import_cargo_unsupported_and_best_effort():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / "src").mkdir()
        (tmp / "src" / "main.rs").write_text("fn main() -> i32 { 0 }\n")
        (tmp / "Cargo.toml").write_text(
            "[package]\n"
            'name = "netapp"\n'
            'version = "0.1.0"\n'
            "\n"
            "[dependencies]\n"
            'serde = "1.0"\n'
            'gitdep = { git = "https://example.com/gitdep.git", rev = "abc123" }\n'
            'local = { path = "../local" }\n'
            "\n"
            "[dev-dependencies]\n"
            'tokio = "1"\n'
            "\n"
            "[build-dependencies]\n"
            'helper = "1"\n'
            "[target.'cfg(unix)'.build-dependencies]\n"
            'cc = "1"\n'
        )
        cargo_before = (tmp / "Cargo.toml").read_text()
        res = run(["import", "cargo"], cwd=tmp)
        assert res.returncode != 0
        assert "target-specific build-dependencies" in res.stderr
        assert "crates.io dependency" not in res.stderr
        assert "git dependencies are not supported" not in res.stderr
        assert not (tmp / "cfpkg.toml").exists()

        res = run(["import", "cargo", "--dry-run", "--best-effort"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert 'serde = { version = "1.0" }' in res.stdout
        assert 'gitdep = { git = "https://example.com/gitdep.git", rev = "abc123" }' in res.stdout
        assert 'local = { path = "../local" }' in res.stdout
        assert 'tokio = { version = "1" }' in res.stdout
        assert 'helper = { version = "1" }' in res.stdout
        assert "warning:" in res.stderr
        assert not (tmp / "cfpkg.toml").exists()

        res = run(["import", "cargo", "--best-effort"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        manifest = (tmp / "cfpkg.toml").read_text()
        assert "Best-effort conversion" in manifest
        assert 'serde = { version = "1.0" }' in manifest
        assert 'gitdep = { git = "https://example.com/gitdep.git", rev = "abc123" }' in manifest
        assert (tmp / "Cargo.toml").read_text() == cargo_before

        # Best-effort must still prune feature entries that reference dropped
        # dependencies so the generated manifest stays valid for metadata/tree.
        feat_proj = tmp / "feat_proj"
        (feat_proj / "src").mkdir(parents=True)
        (feat_proj / "src" / "lib.rs").write_text("pub fn ok() -> i32 { 0 }\n")
        (feat_proj / "Cargo.toml").write_text(
            '[package]\nname = "feat_proj"\nversion = "0.1.0"\n'
            '[build-dependencies]\n'
            'cc = "1"\n'
            '[features]\n'
            'default = []\n'
            'alloc = []\n'
            'bench_extra = ["cc/real_blackbox"]\n'
        )
        res = run(["import", "cargo", "--best-effort"], cwd=feat_proj)
        assert res.returncode == 0, res.stderr
        assert "unavailable dependency 'cc'" in res.stderr
        generated = (feat_proj / "cfpkg.toml").read_text()
        assert 'bench_extra = []' in generated
        non_comment = "\n".join(
            line for line in generated.split("[features]")[1].splitlines()
            if not line.lstrip().startswith("#")
        )
        assert "cc/real_blackbox" not in non_comment
        meta = run(["metadata", "--format-version", "1"], cwd=feat_proj)
        assert meta.returncode == 0, meta.stderr
        tree = run(["tree"], cwd=feat_proj)
        assert tree.returncode == 0, tree.stderr


def test_vendor_registry_dependencies():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_cargo_lib(tmp / "app" / "vendor" / "helper-1.2.0", "helper", "1.2.0",
                        "pub fn value() -> i32 { 40 }\n")
        write_cargo_lib(tmp / "app" / "vendor" / "helper-1.3.0", "helper", "1.3.0",
                        "pub fn value() -> i32 { 42 }\n")
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", helper::value()); 0 }\n",
                  deps='\n[dependencies]\nhelper = { version = "^1.2" }\n')
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        lock = (app / "cfpkg.lock").read_text()
        assert 'source = "registry"' in lock
        assert 'name = "helper"' in lock
        res = run(["tree"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "helper v1.3.0" in res.stdout
        res = run(["metadata", "--format-version", "1"], cwd=app)
        assert res.returncode == 0, res.stderr
        meta = json.loads(res.stdout)
        names = {p["name"]: p for p in meta["packages"]}
        assert "helper" in names and names["helper"]["version"] == "1.3.0"

        # No vendor/cache candidate: clear offline diagnostic.
        app2 = tmp / "app2"
        write_app(app2, "app2", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\nhelper = { version = "1.2" }\n')
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(tmp / "empty-home")
        res = run(["build"], cwd=app2, env=env)
        assert res.returncode != 0
        assert "not available offline" in res.stderr


def test_crate_archive_registry_dependencies():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        home = tmp / "cfpkg_home"
        cache = home / "registry" / "cache" / "index.crates.io-test"
        write_crate_archive(cache, "helper", "1.2.0", "pub fn value() -> i32 { 40 }\n")
        archive = write_crate_archive(cache, "helper", "1.3.0", "pub fn value() -> i32 { 42 }\n")
        archive_bytes = archive.read_bytes()
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", helper::value()); 0 }\n",
                  deps='\n[dependencies]\nhelper = { version = "^1.2" }\n')
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(home)
        env["HOME"] = str(tmp / "nohome")
        env.pop("CFPKG_USE_CARGO_CACHE", None)
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        extracted = home / "registry" / "src" / "cfabric-archives" / "helper-1.3.0"
        assert (extracted / "Cargo.toml").is_file()
        assert (extracted / "src" / "lib.rs").is_file()
        assert archive.read_bytes() == archive_bytes
        assert not (home / "registry" / "src" / "cfabric-archives" / "helper-1.2.0").exists()

        # Cargo's archive cache is also available behind the read-only opt-in.
        cargo_home = tmp / "cargo_home"
        cargo_cache = cargo_home / "registry" / "cache" / "idx"
        other_archive = write_crate_archive(
            cargo_cache, "other", "2.0.0", "pub fn val() -> i32 { 7 }\n")
        other_bytes = other_archive.read_bytes()
        app2 = tmp / "app2"
        write_app(app2, "app2",
                  "fn main() -> i32 { println!(\"{}\", other::val()); 0 }\n",
                  deps='\n[dependencies]\nother = { version = "2.0" }\n')
        env2 = os.environ.copy()
        env2["CFPKG_HOME"] = str(tmp / "archive_home")
        env2["HOME"] = str(tmp / "nohome2")
        env2["CARGO_HOME"] = str(cargo_home)
        env2.pop("CFPKG_USE_CARGO_CACHE", None)
        res = run(["build"], cwd=app2, env=env2)
        assert res.returncode != 0
        assert "not available offline" in res.stderr
        env2["CFPKG_USE_CARGO_CACHE"] = "1"
        res = run(["run"], cwd=app2, env=env2)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"
        assert other_archive.read_bytes() == other_bytes
        assert (tmp / "archive_home" / "registry" / "src" / "cfabric-archives" /
                "other-2.0.0" / "Cargo.toml").is_file()


def test_crate_archive_security():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        home = tmp / "cfpkg_home"
        cache = home / "registry" / "cache" / "idx"
        cache.mkdir(parents=True)
        # Symlink entries are rejected.
        bad_link = cache / "linked-1.0.0.crate"
        with tarfile.open(bad_link, "w:gz") as tar:
            manifest = b'[package]\nname = "linked"\nversion = "1.0.0"\n'
            info = tarfile.TarInfo("linked-1.0.0/Cargo.toml")
            info.size = len(manifest)
            tar.addfile(info, io.BytesIO(manifest))
            link = tarfile.TarInfo("linked-1.0.0/src")
            link.type = tarfile.SYMTYPE
            link.linkname = "../outside"
            tar.addfile(link)
        app = tmp / "app"
        write_app(app, "app", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\nlinked = { version = "1.0" }\n')
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(home)
        env["HOME"] = str(tmp / "nohome")
        res = run(["build"], cwd=app, env=env)
        assert res.returncode != 0
        assert "unsupported tar entry type" in res.stderr

        # Path traversal is rejected before extracting outside the temp tree.
        bad_path = cache / "escape-1.0.0.crate"
        with tarfile.open(bad_path, "w:gz") as tar:
            manifest = b'[package]\nname = "escape"\nversion = "1.0.0"\n'
            info = tarfile.TarInfo("escape-1.0.0/Cargo.toml")
            info.size = len(manifest)
            tar.addfile(info, io.BytesIO(manifest))
            evil = b"owned"
            info = tarfile.TarInfo("escape-1.0.0/../../escaped.txt")
            info.size = len(evil)
            tar.addfile(info, io.BytesIO(evil))
        app2 = tmp / "app2"
        write_app(app2, "app2", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\nescape = { version = "1.0" }\n')
        res = run(["build"], cwd=app2, env=env)
        assert res.returncode != 0
        assert "unsafe or unexpected path" in res.stderr
        assert not (tmp / "escaped.txt").exists()

        # Corrupt gzip trailers are rejected (no checksum bypass).
        good = cache / "tampered-1.0.0.crate"
        write_crate_archive(cache, "tampered", "1.0.0", "pub fn x() -> i32 { 1 }\n")
        data = bytearray(good.read_bytes())
        data[-8] ^= 0xff
        good.write_bytes(data)
        app3 = tmp / "app3"
        write_app(app3, "app3", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\ntampered = { version = "1.0" }\n')
        res = run(["build"], cwd=app3, env=env)
        assert res.returncode != 0
        assert "gzip CRC32 mismatch" in res.stderr


def test_lock_graph_renamed_dependency_avoids_crate_name_collision():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(tmp / "serde", "serde", "pub fn value() -> i32 { 1 }\n")
        write_lib(tmp / "serde_core", "serde_core", "pub fn value() -> i32 { 2 }\n")
        semver = tmp / "semver"
        semver.mkdir(parents=True)
        (semver / "src").mkdir()
        (semver / "src" / "lib.rs").write_text("pub fn value() -> i32 { 3 }\n")
        (semver / "Cargo.toml").write_text(
            "[package]\n"
            'name = "semver"\n'
            'version = "1.0.0"\n'
            "[dependencies]\n"
            'serde = { package = "serde_core", path = "../serde_core", optional = true }\n')
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{} {}\", serde::value(), semver::value()); 0 }\n",
                  deps=(
                      "\n[dependencies]\n"
                      'serde = { path = "../serde" }\n'
                      'semver = { path = "../semver" }\n'
                  ))
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "1 3\n"


def test_dependency_feature_union_across_repeated_edges():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_lib(tmp / "extra", "extra", "pub fn value() -> i32 { 42 }\n")
        write_lib(
            tmp / "util", "util",
            '#[cfg(feature = "extra")]\n'
            "pub fn value() -> i32 { extra::value() }\n"
            '#[cfg(not(feature = "extra"))]\n'
            "pub fn value() -> i32 { 1 }\n",
            deps=(
                "\n[dependencies]\n"
                'extra = { path = "../extra", optional = true }\n'
                "\n[features]\n"
                'extra = ["dep:extra"]\n'
            ),
        )
        write_lib(
            tmp / "mid", "mid", "pub fn value() -> i32 { 2 }\n",
            deps='\n[dependencies]\nutil = { path = "../util" }\n',
        )
        app = tmp / "app"
        write_app(
            app, "app",
            'fn main() -> i32 { println!("{}", util::value()); 0 }\n',
            deps=(
                "\n[dependencies]\n"
                'mid = { path = "../mid" }\n'
                'util = { path = "../util", features = ["extra"] }\n'
            ),
        )
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"


def test_self_dev_dependency_is_ignored():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_app(app, "app", 'fn main() -> i32 { println!("ok"); 0 }\n',
                  deps='\n[dev-dependencies]\napp = { path = "." }\n')
        res = run(["tree"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert "app v0.1.0" in res.stdout
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "ok\n"


def test_external_target_dependency_and_implicit_feature():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        dep = tmp / "app" / "vendor" / "parking-2.0.0"
        dep.mkdir(parents=True)
        (dep / "src").mkdir()
        (dep / "src" / "lib.rs").write_text("pub fn val() -> i32 { 5 }\n")
        (dep / "Cargo.toml").write_text(
            "[package]\n"
            'name = "parking"\n'
            'version = "2.0.0"\n')
        user = tmp / "app" / "vendor" / "listener-1.0.0"
        user.mkdir(parents=True)
        (user / "src").mkdir()
        (user / "src" / "lib.rs").write_text("pub fn value() -> i32 { parking::val() }\n")
        (user / "Cargo.toml").write_text(
            "[package]\n"
            'name = "listener"\n'
            'version = "1.0.0"\n'
            "[features]\n"
            'default = ["std", "extra"]\n'
            'std = ["parking"]\n'
            'extra = ["missing-target-dep/feat"]\n'
            "[target.'cfg(not(target_family = \"wasm\"))'.dependencies.parking]\n"
            'version = "2.0.0"\n'
            "optional = true\n"
            "[target.'cfg(windows)'.dependencies.missingwin]\n"
            'version = "9.9.9"\n')
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", listener::value()); 0 }\n",
                  deps='\n[dependencies]\nlistener = { version = "1.0" }\n')
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(tmp / "empty-home")
        env["HOME"] = str(tmp / "nohome")
        env.pop("CFPKG_USE_CARGO_CACHE", None)
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "5\n"


def test_proc_macro_path_dependency_is_skipped():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        macros = tmp / "macros"
        macros.mkdir(parents=True)
        (macros / "src").mkdir()
        (macros / "src" / "lib.rs").write_text("compile_error!(\"not compiled\");\n")
        (macros / "Cargo.toml").write_text(
            "[package]\n"
            'name = "macros"\n'
            'version = "0.1.0"\n'
            "[lib]\n"
            "proc-macro = true\n")
        app = tmp / "app"
        write_app(app, "app",
                  'fn main() -> i32 { println!("ok"); 0 }\n',
                  deps='\n[dependencies]\nmacros = { path = "../macros" }\n')
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "ok\n"
        graph = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "crate macros" not in graph


def test_online_registry_fetch():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        mock_index = tmp / "mock-index"
        mock_crates = tmp / "mock-crates"
        for version, value, yanked in [
            ("1.2.0", 40, False),
            ("1.3.0", 42, False),
            ("1.4.0", 99, True),
        ]:
            crate = write_crate_archive(
                mock_crates / "helper", "helper", version,
                f"pub fn value() -> i32 {{ {value} }}\n")
            add_online_index_line(mock_index, "helper", version, crate, yanked)

        home = tmp / "cfpkg_home"
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(home)
        env["HOME"] = str(tmp / "nohome")
        env["CFPKG_OFFLINE"] = "0"
        env["CFPKG_INDEX_URL"] = f"file://{mock_index}"
        env["CFPKG_CRATES_URL"] = f"file://{mock_crates}"
        env.pop("CFPKG_USE_CARGO_CACHE", None)
        env.pop("CFPKG_CURL", None)

        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", helper::value()); 0 }\n",
                  deps='\n[dependencies]\nhelper = { version = "^1.2" }\n')
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        cached = home / "registry" / "cache" / "cfabric-online" / "helper-1.3.0.crate"
        assert cached.is_file()
        extracted = home / "registry" / "src" / "cfabric-archives" / "helper-1.3.0"
        assert (extracted / "Cargo.toml").is_file()
        assert not (home / "registry" / "cache" / "cfabric-online" /
                    "helper-1.4.0.crate").exists()

        # Once cached, the extracted archive remains usable offline.
        env_offline = env.copy()
        env_offline["CFPKG_OFFLINE"] = "1"
        env_offline["CFPKG_INDEX_URL"] = "file:///definitely/missing"
        res = run(["run"], cwd=app, env=env_offline)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        # Downloaded checksums are verified against the sparse index.
        bad_crate = write_crate_archive(
            mock_crates / "badsum", "badsum", "1.0.0",
            "pub fn value() -> i32 { 7 }\n")
        index_file = mock_index / cargo_sparse_path("badsum")
        index_file.parent.mkdir(parents=True, exist_ok=True)
        wrong = "0" * 64
        index_file.write_text(json.dumps({
            "name": "badsum", "vers": "1.0.0", "deps": [],
            "cksum": wrong, "features": {}, "yanked": False,
        }, separators=(",", ":")) + "\n")
        app2 = tmp / "app2"
        write_app(app2, "app2",
                  "fn main() -> i32 { println!(\"{}\", badsum::value()); 0 }\n",
                  deps='\n[dependencies]\nbadsum = { version = "1.0" }\n')
        res = run(["build"], cwd=app2, env=env)
        assert res.returncode != 0
        assert "checksum mismatch for downloaded crate" in res.stderr
        assert not (home / "registry" / "cache" / "cfabric-online" /
                    "badsum-1.0.0.crate").exists()
        assert bad_crate.is_file()

        # CFPKG_OFFLINE disables network fetches entirely.
        app3 = tmp / "app3"
        write_app(app3, "app3", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\nonlynear = { version = "1.0" }\n')
        res = run(["build"], cwd=app3, env=env_offline)
        assert res.returncode != 0
        assert "not available offline" in res.stderr


def test_manifest_source_validation():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        cases = [
            ('helper = { path = "../x", git = "../y" }\n', "path and git are mutually exclusive"),
            ('helper = { git = "../x", branch = "a", tag = "b" }\n', "mutually exclusive"),
            ('helper = { }\n', "is missing a source"),
            ('helper = { version = "" }\n', "empty version requirement"),
        ]
        for i, (dep, needle) in enumerate(cases):
            app = tmp / f"app{i}"
            write_app(app, "app", "fn main() -> i32 { 0 }\n",
                      deps="\n[dependencies]\n" + dep)
            res = run(["check"], cwd=app)
            assert res.returncode != 0
            assert needle in res.stderr, res.stderr


def test_cfpkg_home_and_cargo_cache_fallback():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        cargo_source = "pub fn value() -> i32 { 41 }\n"
        home = tmp / "cfpkg_home"
        write_cargo_lib(home / "registry" / "src" / "index" / "helper-1.0.0",
                        "helper", "1.0.0", cargo_source)
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", helper::value() + 1); 0 }\n",
                  deps='\n[dependencies]\nhelper = { version = "1.0.0" }\n')
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(home)
        env["HOME"] = str(tmp / "nohome")
        env.pop("CFPKG_USE_CARGO_CACHE", None)
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"

        # CARGO_HOME is opt-in and requires .cargo-ok.
        cargo_home = tmp / "cargo_home"
        crate_dir = cargo_home / "registry" / "src" / "idx" / "other-2.0.0"
        write_cargo_lib(crate_dir, "other", "2.0.0", "pub fn val() -> i32 { 7 }\n")
        (crate_dir / ".cargo-ok").write_text("")
        app2 = tmp / "app2"
        write_app(app2, "app2",
                  "fn main() -> i32 { println!(\"{}\", other::val()); 0 }\n",
                  deps='\n[dependencies]\nother = { version = "2.0.0" }\n')
        env2 = os.environ.copy()
        env2["CFPKG_HOME"] = str(tmp / "empty_cfpkg")
        env2["HOME"] = str(tmp / "nohome2")
        env2["CARGO_HOME"] = str(cargo_home)
        env2.pop("CFPKG_USE_CARGO_CACHE", None)
        res = run(["build"], cwd=app2, env=env2)
        assert res.returncode != 0
        assert "not available offline" in res.stderr
        env2["CFPKG_USE_CARGO_CACHE"] = "1"
        res = run(["run"], cwd=app2, env=env2)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"

        # Missing .cargo-ok must not be trusted from CARGO_HOME.
        (crate_dir / ".cargo-ok").unlink()
        res = run(["build"], cwd=app2, env=env2)
        assert res.returncode != 0
        assert "not available offline" in res.stderr


def test_registry_checksum_and_symlink_security():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        crate_dir = tmp / "app" / "vendor" / "secure"
        write_cargo_lib(crate_dir, "secure", "1.0.0", "pub fn value() -> i32 { 9 }\n")
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", secure::value()); 0 }\n",
                  deps='\n[dependencies]\nsecure = { version = "1.0.0" }\n')
        lib_hash = hashlib.sha256((crate_dir / "src" / "lib.rs").read_bytes()).hexdigest()
        cargo_hash = hashlib.sha256((crate_dir / "Cargo.toml").read_bytes()).hexdigest()
        checksum = (
            '{"files":{"Cargo.toml":"%s","src/lib.rs":"%s"},"package":null}'
            % (cargo_hash, lib_hash)
        )
        (crate_dir / ".cargo-checksum.json").write_text(checksum)
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "9\n"

        (crate_dir / "src" / "lib.rs").write_text("pub fn value() -> i32 { 99 }\n")
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "checksum mismatch" in res.stderr

        # Fix checksum, then reject symlink inside external dependency.
        lib_hash2 = hashlib.sha256((crate_dir / "src" / "lib.rs").read_bytes()).hexdigest()
        (crate_dir / ".cargo-checksum.json").write_text(
            '{"files":{"Cargo.toml":"%s","src/lib.rs":"%s"},"package":null}'
            % (cargo_hash, lib_hash2))
        outside = tmp / "outside.txt"
        outside.write_text("secret")
        (crate_dir / "link").symlink_to(outside)
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "symlink" in res.stderr


def test_local_git_dependencies():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        repo = tmp / "gitdep"
        write_cargo_lib(repo, "gitdep", "0.1.0", "pub fn val() -> i32 { 41 }\n")
        subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
        subprocess.run(["git", "config", "user.email", "t@example.com"], cwd=repo, check=True)
        subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
        subprocess.run(["git", "add", "."], cwd=repo, check=True)
        subprocess.run(["git", "commit", "-qm", "init"], cwd=repo, check=True)
        rev = subprocess.run(["git", "rev-parse", "HEAD"], cwd=repo,
                             capture_output=True, text=True, check=True).stdout.strip()
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", gitdep::val() + 1); 0 }\n",
                  deps=f'\n[dependencies]\ngitdep = {{ git = "../gitdep", rev = "{rev}" }}\n')
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        lock = (app / "cfpkg.lock").read_text()
        assert 'source = "git"' in lock
        assert f'rev = "{rev}"' in lock

        # Add a second commit and ask for the old revision: local checkout
        # must not be mutated or silently accepted.
        (repo / "src" / "lib.rs").write_text("pub fn val() -> i32 { 99 }\n")
        subprocess.run(["git", "add", "."], cwd=repo, check=True)
        subprocess.run(["git", "commit", "-qm", "second"], cwd=repo, check=True)
        res = run(["build"], cwd=app)
        assert res.returncode != 0
        assert "check it out explicitly" in res.stderr


def test_publish_fetch_update_local_registry():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        lib = tmp / "mylib"
        write_lib(lib, "mylib", "pub fn value() -> i32 { 7 }\n")
        reg = tmp / "registry"
        res = run(["publish", "--local", "--registry-dir", str(reg)], cwd=lib)
        assert res.returncode == 0, res.stderr
        index = reg / "index" / cargo_sparse_path("mylib")
        crate = reg / "crates" / "mylib" / "mylib-0.1.0.crate"
        assert index.is_file() and crate.is_file()
        assert json.loads(index.read_text().splitlines()[-1])["vers"] == "0.1.0"

        app = tmp / "app"
        write_app(app, "app",
                  'fn main() -> i32 { println!("{}", mylib::value()); 0 }\n',
                  deps='\n[dependencies]\nmylib = { version = "0.1" }\n')
        home = tmp / "home"
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(home)
        env["HOME"] = str(tmp / "nohome")
        env["CFPKG_OFFLINE"] = "0"
        env["CFPKG_INDEX_URL"] = f"file://{reg / 'index'}"
        env["CFPKG_CRATES_URL"] = f"file://{reg / 'crates'}"
        env.pop("CFPKG_USE_CARGO_CACHE", None)
        res = run(["fetch"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        lock = (app / "cfpkg.lock").read_text()
        assert 'name = "mylib"' in lock and 'source = "registry"' in lock
        res = run(["fetch", "--locked"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "7\n"

        # Dry-run resolution does not create a lockfile.
        app_dry = tmp / "app_dry"
        write_app(app_dry, "app_dry", "fn main() -> i32 { 0 }\n",
                  deps='\n[dependencies]\nmylib = { version = "0.1" }\n')
        res = run(["fetch", "--dry-run"], cwd=app_dry, env=env)
        assert res.returncode == 0, res.stderr
        assert not (app_dry / "cfpkg.lock").exists()

        # Republishing the same version updates the index checksum and
        # `cfpkg update` refreshes the extracted crate.
        (lib / "src" / "lib.rs").write_text("pub fn value() -> i32 { 9 }\n")
        res = run(["publish", "--local", "--registry-dir", str(reg)], cwd=lib)
        assert res.returncode == 0, res.stderr
        lines = index.read_text().splitlines()
        assert len(lines) == 1
        assert json.loads(lines[0])["cksum"] != "0" * 64
        res = run(["update"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "9\n"

        # Custom registry namespace and bearer token forwarding through curl.
        app2 = tmp / "app2"
        write_app(app2, "app2",
                  'fn main() -> i32 { println!("{}", mylib::value()); 0 }\n',
                  deps='\n[dependencies]\nmylib = { version = "0.1", registry = "acme" }\n')
        log = tmp / "curl.log"
        fake_curl = tmp / "fake_curl.py"
        fake_curl.write_text(
            "#!/usr/bin/env python3\n"
            "import os, shutil, sys\n"
            "args = sys.argv[1:]\n"
            "open(os.environ['CURL_LOG'], 'a').write(repr(args) + '\\n')\n"
            "dest = None\n"
            "if '-o' in args: dest = args[args.index('-o') + 1]\n"
            "url = [a for a in args if a.startswith('http')][-1]\n"
            "reg = os.environ['REG_DIR']\n"
            "if '/index/' in url: path = reg + '/index/' + url.split('/index/', 1)[1]\n"
            "else: path = reg + '/crates/' + url.split('/crates/', 1)[1]\n"
            "if dest: shutil.copyfile(path, dest)\n"
            "else: sys.stdout.write(open(path).read())\n")
        fake_curl.chmod(0o755)
        env2 = env.copy()
        env2.pop("CFPKG_INDEX_URL", None)
        env2.pop("CFPKG_CRATES_URL", None)
        env2["CFPKG_HOME"] = str(tmp / "home2")
        env2["CFPKG_CURL"] = str(fake_curl)
        env2["CURL_LOG"] = str(log)
        env2["REG_DIR"] = str(reg)
        env2["CFPKG_REGISTRY_ACME_INDEX_URL"] = "https://acme.test/index"
        env2["CFPKG_REGISTRY_ACME_CRATES_URL"] = "https://acme.test/crates"
        env2["CFPKG_REGISTRY_ACME_TOKEN"] = "secret-token"
        res = run(["fetch"], cwd=app2, env=env2)
        assert res.returncode == 0, res.stderr
        assert "Authorization: Bearer secret-token" in log.read_text()


def test_network_git_fetch_via_git_wrapper():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        repo = tmp / "repo"
        write_cargo_lib(repo, "gitdep", "0.1.0", "pub fn val() -> i32 { 42 }\n")
        subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
        subprocess.run(["git", "config", "user.email", "t@example.com"], cwd=repo, check=True)
        subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
        subprocess.run(["git", "add", "."], cwd=repo, check=True)
        subprocess.run(["git", "commit", "-qm", "init"], cwd=repo, check=True)
        rev = subprocess.run(["git", "rev-parse", "HEAD"], cwd=repo,
                             capture_output=True, text=True, check=True).stdout.strip()
        real_git = shutil.which("git")
        wrapper_dir = tmp / "bin"
        wrapper_dir.mkdir()
        wrapper = wrapper_dir / "git"
        wrapper.write_text(
            "#!/usr/bin/env python3\n"
            "import os, sys\n"
            f"real = {real_git!r}\n"
            "args = [os.environ['FAKE_REPO'] if a == 'https://example.invalid/repo.git' else a for a in sys.argv[1:]]\n"
            "os.execv(real, [real] + args)\n")
        wrapper.chmod(0o755)
        app = tmp / "app"
        write_app(app, "app",
                  'fn main() -> i32 { println!("{}", gitdep::val()); 0 }\n',
                  deps=f'\n[dependencies]\ngitdep = {{ git = "https://example.invalid/repo.git", rev = "{rev}" }}\n')
        env = os.environ.copy()
        env["CFPKG_HOME"] = str(tmp / "home")
        env["HOME"] = str(tmp / "nohome")
        env["PATH"] = f"{wrapper_dir}:{env.get('PATH', '')}"
        env["FAKE_REPO"] = str(repo)
        env["CFPKG_OFFLINE"] = "0"
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        lock = (app / "cfpkg.lock").read_text()
        assert 'source = "git"' in lock and f'rev = "{rev}"' in lock
        clone = tmp / "home" / "git" / "checkouts"
        assert list(clone.iterdir())


def test_per_crate_cfg_scoping():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        lib = tmp / "libx"
        write_lib(
            lib, "libx",
            "#[cfg(feature = \"magic\")]\n"
            "pub fn value() -> i32 { 1 }\n"
            "#[cfg(not(feature = \"magic\"))]\n"
            "pub fn value() -> i32 { 2 }\n"
            "#[cfg(lib_cfg)]\n"
            "pub fn script_cfg() -> i32 { 3 }\n"
            "#[cfg(not(lib_cfg))]\n"
            "pub fn script_cfg() -> i32 { 4 }\n",
            deps="\n[features]\nmagic = []\n")
        (lib / "build.rs").write_text(
            'fn main() { println!("cargo:rustc-cfg=lib_cfg"); }\n')
        app = tmp / "app"
        write_app(
            app, "app",
            'fn main() -> i32 {\n'
            '    #[cfg(lib_cfg)]\n'
            '    { println!("leak"); }\n'
            '    #[cfg(not(lib_cfg))]\n'
            '    { println!("{} {}", libx::value(), libx::script_cfg()); }\n'
            '    0\n'
            '}\n',
            deps='\n[features]\nmagic = []\n'
                 '[dependencies]\n'
                 'libx = { path = "../libx", default-features = false }\n')
        env = os.environ.copy()
        env["CFPKG_NO_CACHE"] = "1"
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "2 3\n", res.stdout
        # Enabling the root package's same-named feature must not leak into
        # the dependency crate.
        res = run(["run", "--features", "magic"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "2 3\n", res.stdout
        # The dependency's own feature is still activated through the dep.
        manifest = (app / "cfabric.toml").read_text().replace(
            'default-features = false',
            'default-features = false, features = ["magic"]')
        (app / "cfabric.toml").write_text(manifest)
        res = run(["run"], cwd=app, env=env)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "1 3\n", res.stdout


def test_external_crate_features_and_workspace_vendor():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        inner = tmp / "app" / "vendor" / "inner-1.0.0"
        write_cargo_lib(inner, "inner", "1.0.0", "pub fn val() -> i32 { 40 }\n")
        outer = tmp / "app" / "vendor" / "outer-2.0.0"
        write_cargo_lib(
            outer, "outer", "2.0.0",
            '#[cfg(feature = "magic")]\n'
            "pub fn value() -> i32 { 1 }\n"
            '#[cfg(not(feature = "magic"))]\n'
            "pub fn value() -> i32 { inner::val() + 2 }\n",
            deps='\n[dependencies]\ninner = { version = "1.0", optional = true }\n'
                 '[features]\ndefault = ["dep:inner"]\nmagic = []\n')
        app = tmp / "app"
        write_app(app, "app",
                  "fn main() -> i32 { println!(\"{}\", outer::value()); 0 }\n",
                  deps='\n[dependencies]\nouter = { version = "^2.0" }\n')
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"
        graph = (app / "target" / "cfg" / "rust-crates.txt").read_text()
        assert "dep outer inner" in graph

        # Workspace root vendor/ applies to member packages.
        ws = tmp / "ws"
        (ws / "crates" / "app" / "src").mkdir(parents=True)
        (ws / "cfabric.toml").write_text('[workspace]\nmembers = ["crates/*"]\n')
        write_cargo_lib(ws / "vendor" / "helper", "helper", "1.0.0",
                        "pub fn val() -> i32 { 42 }\n")
        (ws / "crates" / "app" / "cfabric.toml").write_text(
            '[package]\nname = "app"\nversion = "0.1.0"\n'
            'language = "rust"\nkind = "bin"\n'
            '[dependencies]\nhelper = { version = "1.0" }\n')
        (ws / "crates" / "app" / "src" / "main.rs").write_text(
            'fn main() -> i32 { println!("{}", helper::val()); 0 }\n')
        res = run(["run", "-p", "app"], cwd=ws)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"


def test_import_cargo_registry_and_git_build():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        repo = tmp / "gitdep"
        write_cargo_lib(repo, "gitdep", "0.1.0", "pub fn val() -> i32 { 1 }\n")
        subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
        subprocess.run(["git", "config", "user.email", "t@example.com"], cwd=repo, check=True)
        subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
        subprocess.run(["git", "add", "."], cwd=repo, check=True)
        subprocess.run(["git", "commit", "-qm", "init"], cwd=repo, check=True)
        app = tmp / "app"
        (app / "src").mkdir(parents=True)
        write_cargo_lib(app / "vendor" / "helper", "helper", "1.2.0",
                        "pub fn value() -> i32 { 40 }\n")
        (app / "Cargo.toml").write_text(
            "[package]\nname = \"app\"\nversion = \"0.1.0\"\n"
            "[dependencies]\n"
            'helper = "1.2.0"\n'
            'gitdep = { git = "../gitdep" }\n'
        )
        (app / "src" / "main.rs").write_text(
            "fn main() -> i32 { println!(\"{}\", helper::value() + gitdep::val() + 1); 0 }\n"
        )
        res = run(["import", "cargo"], cwd=app)
        assert res.returncode == 0, res.stderr
        manifest = (app / "cfpkg.toml").read_text()
        assert 'helper = { version = "1.2.0" }' in manifest
        assert 'gitdep = { git = "../gitdep" }' in manifest
        res = run(["run"], cwd=app)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "42\n"



def test_examples_cfpkg_demo():
    with tempfile.TemporaryDirectory() as tmp:
        demo = Path(tmp) / "cfpkg-demo"
        copy_example("cfpkg-demo", demo)

        res = run(["build"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "Compiling app v0.1.0 (dev)" in res.stderr
        assert "warning: checksum: checksum build script ran" in res.stderr
        assert (demo / "target" / "host" / "dev" / "bin" / "app").is_file()
        assert not (demo / "target" / "host" / "dev" / "bin" / "tools").exists()
        lock = (demo / "cfpkg.lock").read_text()
        for name in ('"app"', '"checksum"', '"codec"', '"testkit"', '"tools"'):
            assert f"name = {name}" in lock

        expected_default = (
            "payload-len: 9\n"
            "crc32: 3421780262\n"
            "build-tag: cfpkg-demo\n"
            "build-script: yes\n"
            "base64-len: 12\n"
            "base64-prefix: 77 84 73 122\n"
        )
        res = run(["run"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == expected_default
        assert "Fresh app v0.1.0 (dev)" in res.stderr
        assert "checksum build script ran" not in res.stderr

        res = run(["run"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == expected_default
        assert "Fresh app v0.1.0 (dev)" in res.stderr

        # rerun-if-env-changed and rerun-if-changed rerun the script while
        # preserving cached outputs/warnings behavior.
        env = os.environ.copy()
        env.pop("CFPKG_DEMO_REBUILD", None)
        env["CFPKG_DEMO_REBUILD"] = "one"
        res = run(["run"], cwd=demo, env=env)
        assert res.returncode == 0, res.stderr
        assert "checksum build script ran" in res.stderr
        assert res.stdout == expected_default
        res = run(["run"], cwd=demo, env=env)
        assert res.returncode == 0, res.stderr
        assert "checksum build script ran" not in res.stderr
        env["CFPKG_DEMO_REBUILD"] = "two"
        res = run(["run"], cwd=demo, env=env)
        assert res.returncode == 0, res.stderr
        assert "checksum build script ran" in res.stderr

        lib = demo / "crates" / "checksum" / "src" / "lib.rs"
        lib.write_text(lib.read_text() + "\n// watched source change\n")
        res = run(["build"], cwd=demo, env=env)
        assert res.returncode == 0, res.stderr
        assert "checksum build script ran" in res.stderr

        res = run(["run", "--no-default-features"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "payload-len: 9\n"

        res = run(["run", "--no-default-features", "--features", "extended"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == (
            "payload-len: 9\n"
            "crc32: 3421780262\n"
            "adler32: 152961502\n"
            "fnv1a64: 492395637191921148\n"
            "build-tag: cfpkg-demo\n"
            "build-script: yes\n"
        )

        res = run(["run", "--features", "compress"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "lz77-sum: 345\n" in res.stdout
        assert "base64-len: 12\n" in res.stdout

        expected_tools = (
            "checksum vectors: ok\n"
            "base64 prefix: 77 84 73 122\n"
            "lz77 sum: 345\n"
            "build-tag: cfpkg-demo\n"
        )
        res = run(["run", "-p", "tools"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == expected_tools
        assert (demo / "target" / "host" / "dev" / "bin" / "tools").is_file()

        res = run(["test"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "crc32_matches_testkit" in res.stdout
        assert "base64_encodes_known_prefix" in res.stdout
        assert "test result: ok." in res.stdout

        res = run(["test", "--workspace", "--all-features"], cwd=demo)
        assert res.returncode == 0, res.stderr
        for name in ("adler32_vector", "fnv1a64_vector", "lz77_vectors",
                     "extended_digests_match_testkit"):
            assert name in res.stdout

        res = run(["build", "--workspace"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "Compiling checksum v0.1.0 (dev)" in res.stderr

        res = run(["tree", "--workspace"], cwd=demo)
        assert res.returncode == 0, res.stderr
        for name in ("app v0.1.0", "checksum v0.1.0", "codec v0.1.0",
                     "testkit v0.1.0", "tools v0.1.0"):
            assert name in res.stdout

        res = run(["metadata"], cwd=demo)
        assert res.returncode == 0, res.stderr
        meta = json.loads(res.stdout)
        assert len(meta["workspace_members"]) == 5
        assert sorted(p["name"] for p in meta["packages"]) == [
            "app", "checksum", "codec", "testkit", "tools"
        ]

        res = run(["clean"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert not (demo / "target").exists()


def test_examples_cargo_import_demo():
    with tempfile.TemporaryDirectory() as tmp:
        demo = Path(tmp) / "cargo-import-demo"
        copy_example("cargo-import-demo", demo, ignore_generated_manifests=True)
        assert not list(demo.rglob("cfpkg.toml"))

        res = run(["import", "cargo", "--workspace"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "ignored package.edition" in res.stderr
        root = (demo / "cfpkg.toml").read_text()
        assert "[workspace]" in root
        assert 'members = ["crates/*"]' in root
        assert 'default-members = ["crates/app"]' in root

        app = (demo / "crates" / "app" / "cfpkg.toml").read_text()
        assert 'version = "0.2.0"' in app
        assert 'checksum = { path = "../checksum" }' in app
        assert ('fancy = { path = "../extra", package = "extra", '
                'optional = true }') in app
        assert 'default = ["with-fancy"]' in app
        assert 'with-fancy = ["dep:fancy", "fancy/double"]' in app

        checksum = (demo / "crates" / "checksum" / "cfpkg.toml").read_text()
        assert 'kind = "lib"' in checksum
        assert "[lib]" in checksum
        assert 'name = "digest"' in checksum
        assert "adler32 = []" in checksum
        extra = (demo / "crates" / "extra" / "cfpkg.toml").read_text()
        assert "double = []" in extra
        assert (demo / "crates" / "tools" / "cfpkg.toml").is_file()

        expected_default = (
            "crc32: 3421780262\n"
            "adjusted: 160525\n"
            "build-script: yes\n"
            "build-tag: import-demo\n"
        )
        res = run(["run"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == expected_default
        assert "warning: checksum: import demo build script ran" in res.stderr
        res = run(["run"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == expected_default
        assert "Fresh app v0.2.0 (dev)" in res.stderr
        assert "import demo build script ran" not in res.stderr

        res = run(["run", "--no-default-features"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "crc32: 3421780262\nbuild-tag: import-demo\n"

        res = run(["test"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "adjusted_crc32" in res.stdout
        assert "crc32_vector" not in res.stdout  # checksum is not a default member

        res = run(["test", "--workspace"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert "crc32_vector" in res.stdout
        assert "adjusted_crc32" in res.stdout

        res = run(["build", "--workspace"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert (demo / "target" / "host" / "dev" / "bin" / "tools").is_file()
        res = run(["run", "-p", "tools"], cwd=demo)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "tools crc32: 3421780262\nbuild-tag: import-demo\n"

        res = run(["metadata"], cwd=demo)
        assert res.returncode == 0, res.stderr
        meta = json.loads(res.stdout)
        assert len(meta["workspace_members"]) == 4
        assert sorted(p["name"] for p in meta["packages"]) == [
            "app", "checksum", "extra", "tools"
        ]


def test_profile_options():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        manifest = simple_manifest(
            "demo",
            "[profile.ci]\ndebug = false\nflags = [\"-g0\"]\n",
        )
        write_project(tmp, manifest)
        res = run(["build", "--profile", "ci"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert (tmp / "target" / "host" / "ci" / "bin" / "demo").is_file()
        assert "Compiling demo v0.1.0 (ci)" in res.stderr

        res = run(["build", "--profile=missing"], cwd=tmp)
        assert res.returncode != 0
        assert "unknown profile 'missing'" in res.stderr

        res = run(["build", "--release", "--profile", "dev"], cwd=tmp)
        assert res.returncode == 2
        assert "cannot be combined" in res.stderr

        res = run(["build", "--target", "wasm"], cwd=tmp)
        assert res.returncode == 2
        assert "unknown target 'wasm'" in res.stderr

        res = run(["build", "--unknown-option"], cwd=tmp)
        assert res.returncode == 2
        assert "unknown option '--unknown-option'" in res.stderr


def test_all_frontend_providers():
    # Every name in the compiler registry is a valid package language, including
    # aliases where cfpkg uses the older Rust spelling. Build on a fully hosted x64
    # compiler; other architectures may intentionally disable frontends.
    import platform
    registry = (ROOT / "src/frontend/frontend.c").read_text()
    languages = re.findall(r'\[CF_LANG_\w+\]\s*=\s*\{"([^"\n]+)"', registry)
    assert len(languages) >= 39
    with tempfile.TemporaryDirectory() as tmp:
        for language in languages:
            path = Path(tmp) / language
            made = run(["new", "--lang", language, str(path)])
            assert made.returncode == 0, (language, made.stderr)
            if language == "objc":
                if sys.platform in ("linux", "darwin"):
                    for arch, cpu in (("arm64", 12), ("x86_64", 7)):
                        target = arch + "-macos"
                        result = run(["build", "--target", target, "--cfabric", str(CFABRIC)], cwd=path)
                        assert result.returncode == 0, result
                        image = (path / "target" / target / "dev/bin/objc").read_bytes()
                        assert image[:8] == bytes([207, 250, 237, 254, cpu, 0, 0, 1])
                        assert b"Foundation.framework" in image
                if sys.platform == "darwin":
                    result = run(["run", "--cfabric", str(CFABRIC)], cwd=path)
                    assert result.returncode == 0 and result.stdout == "Hello from CFabric!\n", result
                continue
            if sys.platform != "linux" or platform.machine() != "x86_64":
                continue
            built = run(["run" if language == "wrenvm" else "build", "--cfabric", str(CFABRIC)], cwd=path)
            assert built.returncode == 0, (language, built.stderr)
        if sys.platform == "darwin":
            app, math = Path(tmp) / "swapp", Path(tmp) / "mathobjc"
            assert run(["new", "--lang", "swift", str(app)]).returncode == 0
            assert run(["new", "--lang", "objc", "--lib", str(math)]).returncode == 0
            with (app / "cfpkg.toml").open("a") as f:
                f.write('\n[dependencies]\nmathobjc = { path = "../mathobjc" }\n')
            (app / "src/main.swift").write_text(
                '@_extern(c) func add(_ a: Int, _ b: Int) -> Int\nprint(add(20, 22))\n')
            assert run(["check", "--cfabric", str(CFABRIC)], cwd=app).returncode == 0
            result = run(["run", "--cfabric", str(CFABRIC)], cwd=app)
            assert result.returncode == 0 and result.stdout == "42\n", result
        # Real multi-TU native link; no subprocess or generated JS computation.
        if sys.platform == "linux" and platform.machine() == "x86_64":
            app, math = Path(tmp) / "app", Path(tmp) / "math"
            assert run(["new", "--lang", "typescript", str(app)]).returncode == 0
            assert run(["new", "--lang", "c", "--lib", str(math)]).returncode == 0
            with (app / "cfpkg.toml").open("a") as f:
                f.write('\n[dependencies]\nmath = { path = "../math" }\n')
            (app / "src/Math.ts").write_text(
                'import type { Int32, NativeModule } from "cfabric:native";\n'
                'import { NativeModuleRegistry } from "cfabric:native";\n'
                'export interface Spec extends NativeModule { add(a: Int32, b: Int32): Int32; }\n'
                'export default NativeModuleRegistry.getEnforcing<Spec>("");\n')
            (app / "src/main.ts").write_text('import math from "./Math.js";\nconsole.log(math.add(20, 22));\n')
            result = run(["run", "--cfabric", str(CFABRIC)], cwd=app)
            assert result.returncode == 0 and result.stdout == "42\n", result
            assert run(["check", "--cfabric", str(CFABRIC)], cwd=app).returncode == 0


def test_pkg_config():
    with tempfile.TemporaryDirectory() as tmp:
        app = Path(tmp) / "app"
        env = dict(os.environ, PKG_CONFIG_PATH=tmp, PKG_CONFIG_LIBDIR="")
        manifest = simple_manifest(extra='pkg-config = ["probe >= 2"]\n').replace('"rust"', '"c"')
        write_project(app, manifest + '[dependencies]\nhelper = { path = "helper" }\n', None)
        (app / "src/main.c").write_text("int helper(void); int main(void) { return helper() + BASE; }\n")
        dep = app / "helper"
        write_project(dep, '[package]\nname = "helper"\nversion = "1.0.0"\nlanguage = "c"\n'
                      'kind = "lib"\npkg-config = ["extra"]\n', None)
        (dep / "src/lib.c").write_text("int helper(void) { return EXTRA; }\n")
        (Path(tmp) / "extra.pc").write_text("Name: extra\nVersion: 1\nCflags: -DEXTRA=2\n")
        pc = Path(tmp) / "probe.pc"
        pc.write_text("Name: probe\nVersion: 2\nCflags: -DBASE=40\n")

        def invoke(command):
            return run([command, "--cfabric", str(CFABRIC)], cwd=app, env=env)

        checked = invoke("check")
        assert checked.returncode == 0, checked.stderr
        result = invoke("run")
        assert result.returncode == 42, result.stderr
        pc.write_text("Name: probe\nVersion: 1\nCflags: -DBASE=40\n")
        result = invoke("build")
        assert result.returncode != 0 and "requires >= 2" in result.stderr, result.stderr
        (app / "cfabric.toml").write_text(manifest.replace("probe >= 2", ""))
        result = run(["metadata"], cwd=app)
        assert result.returncode != 0 and "package.pkg-config" in result.stderr, result.stderr


def test_polyglot_native_package():
    import platform
    if sys.platform != "linux" or platform.machine() != "x86_64":
        return
    with tempfile.TemporaryDirectory() as tmp:
        demo = Path(tmp) / "demo"
        shutil.copytree(ROOT / "examples/cfpkg_polyglot_demo", demo,
                        ignore=shutil.ignore_patterns("target", "cfpkg.lock"))
        app = demo / "app"
        checked = run(["check", "--cfabric", str(CFABRIC)], cwd=app)
        assert checked.returncode == 0, checked.stderr
        result = run(["run", "--cfabric", str(CFABRIC)], cwd=app)
        assert result.returncode == 0 and result.stdout == "Quote: 37\nSigned: -33\n", result
        # A real linked object contains both native symbols, including an
        # unresolved C call in the independently compiled Python object.
        obj = next((app / "target").rglob("polyglot-*.o"))
        if shutil.which("nm"):
            symbols = subprocess.check_output(["nm", str(obj)], text=True)
            assert " T py_quote" in symbols and " U c_adjust" in symbols, symbols
        charge = demo / "charge/src/lib.c"
        charge.write_text(charge.read_text().replace("* 5", "* 6"))
        result = run(["run", "--cfabric", str(CFABRIC)], cwd=app)
        assert result.returncode == 0 and result.stdout == "Quote: 44\nSigned: -40\n", result
        # Unsupported ABI annotations are rejected, not silently coerced.
        py = demo / "pricing/src/lib.py"
        py.write_text(py.read_text().replace("units: i32", "units: float"))
        assert run(["check", "--cfabric", str(CFABRIC)], cwd=app).returncode != 0


def test_cfabric_override_and_run_args():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        write_project(tmp, simple_manifest("demo"))

        res = run(["build", "--cfabric", str(tmp / "missing-cfabric")], cwd=tmp)
        assert res.returncode != 0
        assert "cfabric executable not found" in res.stderr

        env = os.environ.copy()
        env["CFABRIC"] = str(CFABRIC)
        res = run(["build"], cwd=tmp, env=env)
        assert res.returncode == 0, res.stderr

        res = run(["run", "--", "--ignored-flag"], cwd=tmp)
        assert res.returncode == 0, res.stderr
        assert res.stdout == "ok\n"

        res = run(["run", "extra"], cwd=tmp)
        assert res.returncode == 2
        assert "unexpected argument" in res.stderr


def test_watch_providers():
    # Keep logs outside the package. Generated database files and in-tree Make
    # outputs must not cause another build while the sources are idle.
    for provider in ("cc", "make", "python", "ts"):
        with tempfile.TemporaryDirectory() as work:
            parent = Path(work)
            app = parent / "app"
            src = app / "src"
            src.mkdir(parents=True)
            log = parent / "log"
            if provider in ("cc", "make"):
                lang = "c"
                tool = f'toolchain = "{provider}"\n'
            else:
                lang = provider
                tool = ""
            manifest = app / "cfabric.toml"
            manifest.write_text('[package]\nname = "demo"\nversion = "1.0.0"\n'
                                f'language = "{lang}"\n{tool}')
            args = [CFPKG, "b", "--watch"]
            if provider == "cc":
                args += ["-j2", "--compile-commands", "-nf", "trace"]
                with manifest.open("a") as f:
                    f.write('[features]\ntrace = []\n')
                source = src / "value.h"
                source.write_text("#define VALUE 13\n")
                (src / "main.c").write_text('#include "value.h"\n'
                    '#ifndef CFPKG_FEATURE_TRACE\n#error missing feature\n#endif\n'
                    'int main(void) { return VALUE; }\n')
                artifact = app / "target/host/dev/bin/demo"
            elif provider == "make":
                source = src / "main.c"
                source.write_text("first")
                (app / "Makefile").write_text("all:\n\t@cat src/main.c >> output\n")
                artifact = app / "output"
            else:
                ext = "py" if provider == "python" else "ts"
                source = src / f"main.{ext}"
                source.write_text("first")
                compiler = parent / "compiler"
                compiler.write_text(f"#!{sys.executable}\nimport sys\nfrom pathlib import Path\n"
                                    "Path(sys.argv[sys.argv.index('-o') + 1]).write_text("
                                    f"Path({str(source)!r}).read_text())\n")
                compiler.chmod(0o755)
                args += ["--cfabric", compiler]
                artifact = app / "target/host/dev/bin/demo"

            def wait_for(predicate):
                deadline = time.monotonic() + 10
                while not predicate():
                    assert proc.poll() is None and time.monotonic() < deadline, log.read_text()
                    time.sleep(.04)

            with log.open("w") as out:
                proc = subprocess.Popen(args, cwd=app, stdout=out, stderr=out, start_new_session=True)
            try:
                wait_for(artifact.exists)
                if provider == "cc":
                    db = app / "compile_commands.json"
                    stamp = db.stat().st_mtime_ns
                    time.sleep(1.1)
                    assert db.stat().st_mtime_ns == stamp, log.read_text()
                    source.write_text("#error broken\n")
                    wait_for(lambda: "build failed; waiting for changes" in log.read_text())
                    source.write_text("#define VALUE 42\n")
                    wait_for(lambda: log.read_text().count(" -o target/host/dev/bin/demo") >= 2)
                    wait_for(lambda: artifact.exists() and os.access(artifact, os.X_OK)
                             and subprocess.run([artifact]).returncode == 42)
                else:
                    wait_for(lambda: artifact.read_text() == "first")
                    source.write_text("edited")
                    expected = "firstedited" if provider == "make" else "edited"
                    wait_for(lambda: artifact.read_text() == expected)
                    if provider == "make":
                        time.sleep(1.1)
                        assert artifact.read_text() == expected, log.read_text()
            finally:
                if proc.poll() is None:
                    os.killpg(proc.pid, signal.SIGINT)
                proc.wait(timeout=10)


def test_build_watch():
    # Keep compiler fixtures/logs outside the watched tree. A fake compiler
    # isolates scheduling and cache behaviour from the Rust frontend.
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        dep = tmp / "dep"
        write_project(app, simple_manifest("app", '\n[dependencies]\ndep = { path = "../dep" }\n'
                                           '[[bin]]\nname = "app"\npath = "src/linked/main.rs"\n'))
        write_project(dep, '[package]\nname = "dep"\nversion = "0.1.0"\nlanguage = "rust"\nkind = "lib"\n', None)
        dep_source = dep / "src" / "lib.rs"
        dep_source.write_text("fn value() -> i32 { 1 }\n")
        linked = tmp / "linked"
        linked.mkdir()
        (app / "src" / "linked").symlink_to(linked, target_is_directory=True)
        main_source = linked / "main.rs"
        (app / "src" / "main.rs").rename(main_source)
        launch_dir = app / "work"
        launch_dir.mkdir()
        (app / "src" / "target").mkdir()
        log = tmp / "calls"
        gate = tmp / "gate"
        compiler = tmp / "compiler"
        compiler.write_text(
            f"#!{sys.executable}\n"
            "import sys, time\nfrom pathlib import Path\n"
            f"log = Path({str(log)!r})\n"
            f"gate = Path({str(gate)!r})\n"
            "source = Path(sys.argv[-1]).read_text()\n"
            "with log.open('a') as f: f.write(source.replace('\\n', ' ') + '\\n')\n"
            "if source == 'bad':\n"
            "    Path(sys.argv[sys.argv.index('-o') + 1]).write_text('broken')\n"
            "    sys.exit(2)\n"
            "if source == 'slow':\n"
            "    until = time.monotonic() + 10\n"
            "    while not gate.exists() and time.monotonic() < until: time.sleep(.02)\n"
            "Path(sys.argv[sys.argv.index('-o') + 1]).write_text(source)\n"
        )
        compiler.chmod(0o755)
        diagnostics = tmp / "stderr"
        with diagnostics.open("w") as out:
            proc = subprocess.Popen(
                [str(CFPKG), "build", "--watch", "--cfabric", str(compiler)],
                cwd=launch_dir, stdout=subprocess.DEVNULL, stderr=out,
                start_new_session=True,
            )

        def wait_until(predicate):
            deadline = time.monotonic() + 10
            while not predicate():
                assert proc.poll() is None, diagnostics.read_text()
                assert time.monotonic() < deadline, diagnostics.read_text()
                time.sleep(.025)

        def calls():
            return log.read_text().splitlines() if log.exists() else []

        def wait_calls(n):
            wait_until(lambda: len(calls()) >= n)
            assert len(calls()) == n, calls()

        def quiet(n):
            time.sleep(1.2)  # More than two idle polls.
            assert len(calls()) == n, diagnostics.read_text()

        try:
            artifact = app / "target" / "host" / "dev" / "bin" / "app"
            wait_calls(1)
            wait_until(artifact.exists)
            quiet(1)
            (app / "target" / "generated.h").write_text("generated")
            (app / "cfpkg.lock").touch()
            quiet(1)
            # Added, changed and removed source/header-like inputs.
            new = app / "src" / "target" / "extra.rs"
            new.write_text("a")
            wait_calls(2)
            new.write_text("b")
            wait_calls(3)
            new.unlink()
            wait_calls(4)
            # A transitive package lives outside the watched project root.
            dep_source.write_text("fn value() -> i32 { 2 }\n")
            wait_calls(5)
            main_source.write_text("bad")
            wait_calls(6)
            wait_until(lambda: "build failed; waiting for changes" in diagnostics.read_text())
            quiet(6)
            # Compiler is still running when the next edit arrives.
            main_source.write_text("slow")
            wait_calls(7)
            main_source.write_text("fixed")
            launch_dir.rmdir()
            gate.touch()
            wait_calls(8)
            wait_until(lambda: artifact.exists() and artifact.read_text() == "fixed")
            quiet(8)
            manifest = app / "cfabric.toml"
            valid = manifest.read_text()
            manifest.write_text("broken manifest")
            wait_until(lambda: "cfabric.toml:" in diagnostics.read_text() or
                       "error: " in diagnostics.read_text().split("build failed; waiting for changes")[-1])
            quiet(8)
            manifest.write_text(valid.replace("0.1.0", "0.2.0"))
            wait_calls(9)
            quiet(9)
            main_source.write_text("bad")
            wait_calls(10)
            wait_until(lambda: artifact.read_text() == "broken")
            main_source.write_text("fixed")
            wait_calls(11)
            wait_until(lambda: artifact.read_text() == "fixed")
            quiet(11)
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGINT)
            proc.wait(timeout=10)
        assert proc.returncode == -signal.SIGINT, diagnostics.read_text()


def test_watch_build_script_input():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        app = tmp / "app"
        write_project(app, simple_manifest("demo"))
        (app / "build.rs").write_text("fn main() {}")
        external = tmp / "input.txt"
        external.write_text("a")
        log = tmp / "calls"
        gate = tmp / "gate"
        ready = tmp / "ready"
        compiler = tmp / "compiler"
        script = (
            '#!/bin/sh\n'
            'echo cargo:rerun-if-changed=../input.txt\n'
            'cp ../input.txt "$OUT_DIR/input.txt"\n'
            'if [ "$(cat "$OUT_DIR/input.txt")" = b ]; then\n'
            '  touch ../ready\n'
            '  while [ ! -e ../gate ]; do sleep 0.02; done\n'
            'fi\n'
        )
        compiler.write_text(
            f"#!{sys.executable}\n"
            "import sys\nfrom pathlib import Path\n"
            f"with Path({str(log)!r}).open('a') as f: f.write(Path(sys.argv[-1]).name + '\\n')\n"
            "out = Path(sys.argv[sys.argv.index('-o') + 1])\n"
            "if Path(sys.argv[-1]).name == 'build.rs':\n"
            f"    out.write_text({script!r})\n"
            "    out.chmod(0o755)\n"
            "else: out.write_text('artifact')\n"
        )
        compiler.chmod(0o755)
        diagnostics = tmp / "stderr"
        with diagnostics.open("w") as out:
            proc = subprocess.Popen(
                [str(CFPKG), "b", "--watch", "--cfabric", str(compiler)],
                cwd=app, stdout=subprocess.DEVNULL, stderr=out,
                start_new_session=True,
            )
        def wait_calls(n):
            deadline = time.monotonic() + 10
            while not log.exists() or len(log.read_text().splitlines()) < n:
                assert proc.poll() is None and time.monotonic() < deadline, diagnostics.read_text()
                time.sleep(.025)

        try:
            wait_calls(2)
            time.sleep(1.2)
            assert log.read_text().splitlines() == ["build.rs", "main.rs"], diagnostics.read_text()
            external.write_text("b")
            deadline = time.monotonic() + 10
            while not ready.exists():
                assert proc.poll() is None and time.monotonic() < deadline, diagnostics.read_text()
                time.sleep(.025)
            external.write_text("c")
            gate.touch()
            wait_calls(4)
            generated = list((app / "target" / "cfg" / "build").glob("*/out/input.txt"))
            assert len(generated) == 1 and generated[0].read_text() == "c"
            time.sleep(1.2)
            assert log.read_text().splitlines() == ["build.rs", "main.rs", "main.rs", "main.rs"], diagnostics.read_text()
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGINT)
            proc.wait(timeout=10)


def test_watch_workspace_members():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        ws = tmp / "ws"
        first = ws / "crates" / "first"
        second = ws / "crates" / "second"
        write_project(first, simple_manifest("first"))
        (ws / "cfabric.toml").write_text('[workspace]\nmembers = ["crates/*"]\n')
        log = tmp / "calls"
        compiler = tmp / "compiler"
        compiler.write_text(
            f"#!{sys.executable}\n"
            "import sys\nfrom pathlib import Path\n"
            f"with Path({str(log)!r}).open('a') as f: f.write(Path.cwd().name + '\\n')\n"
            "Path(sys.argv[sys.argv.index('-o') + 1]).write_text('artifact')\n"
        )
        compiler.chmod(0o755)
        diagnostics = tmp / "stderr"
        with diagnostics.open("w") as out:
            proc = subprocess.Popen(
                [str(CFPKG), "build", "--workspace", "--watch", "--cfabric", str(compiler)],
                cwd=ws, stdout=subprocess.DEVNULL, stderr=out, start_new_session=True,
            )
        def wait_until(predicate):
            deadline = time.monotonic() + 10
            while not predicate():
                assert proc.poll() is None and time.monotonic() < deadline, diagnostics.read_text()
                time.sleep(.025)
        try:
            wait_until(lambda: log.exists() and log.read_text().splitlines() == ["first"])
            write_project(second, simple_manifest("second"))
            wait_until(lambda: log.read_text().splitlines() == ["first", "second"])
            time.sleep(1.2)
            assert log.read_text().splitlines() == ["first", "second"], diagnostics.read_text()
            shutil.rmtree(second)
            wait_until(lambda: "second" not in (ws / "cfpkg.lock").read_text())
            time.sleep(1.2)
            assert log.read_text().splitlines() == ["first", "second"], diagnostics.read_text()
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGINT)
            proc.wait(timeout=10)


def test_import_swiftpm():
    if not shutil.which("swift"):
        return
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        sample = ROOT / "examples/swift"
        for name in ("Package.swift", "dice.swift"):
            shutil.copy(sample / name, root)
        dest = root / "cfpkg.toml"
        expected = (sample / "cfabric.toml").read_text()
        r = run(["import", "swiftpm", "--print", str(root / "Package.swift")])
        assert r.returncode == 0 and r.stdout == expected and not dest.exists(), r
        r = run(["import", "swiftpm"], root)
        assert r.returncode == 0 and dest.read_text() == expected, r.stderr
        r = run(["import", "swiftpm"], root)
        assert r.returncode != 0 and "already exists" in r.stderr, r.stderr
        if sys.platform == "darwin":
            r = run(["run"], root)
            assert r.returncode == 0 and int(r.stdout) in range(1, 7), r.stderr
        package = root / "Package.swift"
        package.write_text(package.read_text().replace(".executableTarget(", ".target("))
        r = run(["import", "swiftpm", "--print"], root)
        assert r.returncode != 0 and "one SwiftPM executable" in r.stderr, r.stderr
        assert dest.read_text() == expected


def test_mixed_frontend_sources():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        manifest = root / "cfpkg.toml"
        text = """[package]
name = "mixed"
version = "0.1.0"
language = "c"

[[bin]]
name = "mixed"
path = "main.c"
extra-sources = ["a.cc", "b.py", "c.rs"]
"""
        manifest.write_text(text)
        (root / "main.c").write_text(
            "int twice(int); int plus(int); int inc(int);\n"
            "int main(void) { return inc(plus(twice(19))) != 42; }\n")
        (root / "a.cc").write_text('extern "C" int twice(int n) { return n+n; }\n')
        (root / "b.py").write_text('@cfabric_export\ndef plus(n: i32) -> i32:\n    return n + 3\n')
        (root / "c.rs").write_text('#[no_mangle]\npub extern "C" fn inc(n: i32) -> i32 { n + 1 }\n')
        for cmd in ("check", "run"):
            result = run([cmd], root)
            assert result.returncode == 0, result
        # Resolve one of the same inputs through the package graph.
        dep = root / "mathlib"
        (dep / "src").mkdir(parents=True)
        (dep / "cfpkg.toml").write_text(
            '[package]\nname="mathlib"\nversion="0.1.0"\nlanguage="python"\nkind="lib"\n')
        (root / "b.py").rename(dep / "src/lib.py")
        manifest.write_text(text.replace('"b.py", ', '') +
                            '[dependencies]\nmathlib = { path = "mathlib" }\n')
        result = run(["run"], root)
        assert result.returncode == 0, result
        (dep / "src/lib.py").rename(root / "b.py")
        (root / "unknown.xyz").write_text("int inc(int n) { return n+1; }\n")
        manifest.write_text(text.replace("c.rs", "unknown.xyz"))
        for cmd in ("check", "build"):
            result = run([cmd], root)
            assert result.returncode and "unknown link source extension" in result.stderr, result


def test_c_chapel_sources():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        manifest = root / "cfpkg.toml"
        text = """[package]
name = "mixed"
version = "0.1.0"
language = "c"
inputs = ["main.c"]

[[bin]]
name = "mixed"
path = "main.c"
extra-sources = ["helper.c", "math.chpl"]
"""
        manifest.write_text(text)
        (root / "main.c").write_text(
            '#include <stdio.h>\nint helper(void);\n'
            'int main(void) { printf("%d\\n", helper()); return 0; }\n')
        (root / "helper.c").write_text("int add(int); int helper(void) { return add(40); }\n")
        chapel = root / "math.chpl"
        for n in (2, 3):
            chapel.write_text(f"export proc add(n: int(32)): int(32) {{ return (n+{n}):int(32); }}\n")
            result = run(["run"], root)
            assert result.returncode == 0 and result.stdout.strip() == str(40 + n), result
        chapel.write_text("invalid chapel")
        result = run(["check"], root)
        assert result.returncode and "chapel" in result.stderr.lower(), result
        for bad in ("../math.chpl", "-flag.c", "main.c", "helper.c", "math.o"):
            manifest.write_text(text.replace("math.chpl", bad))
            result = run(["check"], root)
            assert result.returncode and "extra source" in result.stderr, result


def test_import_swiftpm_sources():
    if not shutil.which("swift"):
        return
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        package = root / "Package.swift"
        package.write_text("""// swift-tools-version: 5.9
import PackageDescription
let package = Package(name: "Suite", targets: [
    .executableTarget(name: "Demo", path: "App", exclude: ["Ignored.swift"]),
    .testTarget(name: "DemoTests", dependencies: ["Demo"])
])
""")
        app = root / "App"
        app.mkdir()
        (app / "Answer.swift").write_text("func answer() -> Int { return 42 }\n")
        main = app / "main.swift"
        main.write_text("print(answer())\n")
        (app / "Ignored.swift").write_text("invalid swift")
        tests = root / "Tests/DemoTests"
        tests.mkdir(parents=True)
        (tests / "Tests.swift").touch()
        r = run(["import", "swiftpm"], root)
        assert r.returncode == 0, r.stderr
        dest = root / "cfpkg.toml"
        text = dest.read_text()
        assert 'path = "App/Answer.swift"' in text and '"App/main.swift"' in text, text
        assert 'Ignored.swift' not in text and 'Tests.swift' not in text
        r = run(["check"], root)
        assert r.returncode == 0, r.stderr
        for expected in (42, 43):
            main.write_text(f"print(answer() + {expected - 42})\n")
            r = run(["run"], root)
            assert r.returncode == 0 and r.stdout.strip() == str(expected), r

        for bad in ("../outside.swift", "App/Answer.swift", "-flag.swift", "App/other.c"):
            dest.write_text(text.replace("App/main.swift", bad))
            r = run(["check"], root)
            assert r.returncode and "Swift source" in r.stderr, r
        dest.write_text(text)

        package.write_text(package.read_text().replace('.testTarget(', """
    .target(name: "Core"),
    .executableTarget(name: "Other", dependencies: ["Core"]),
    .testTarget("""))
        for file in ("Sources/Core/Core.swift", "Sources/Other/main.swift"):
            (root / file).parent.mkdir(parents=True)
            (root / file).touch()
        r = run(["import", "swiftpm", "--print"], root)
        assert r.returncode and "--target" in r.stderr, r
        args = ["import", "swiftpm", "--print", "--target", "Other"]
        r = run(args, root)
        assert r.returncode and "--sources-only" in r.stderr, r
        r = run([*args, "--sources-only"], root)
        assert r.returncode == 0 and "warning" in r.stderr, r
        assert '"Core"' in r.stdout and '"Sources/Other/main.swift"' in r.stdout, r
        assert dest.read_text() == text


def test_frameworks():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        for name in ("cfabric.toml", "dice.swift"):
            shutil.copy(ROOT / "examples/swift" / name, root)
        if sys.platform == "darwin":
            r = run(["check"], root)
            assert r.returncode == 0, r.stderr
            r = run(["run"], root)
            assert r.returncode == 0 and int(r.stdout) in range(1, 7), r.stderr
        manifest = root / "cfabric.toml"
        manifest.write_text(manifest.read_text().replace("Security", "-bad"))
        r = run(["check"], root)
        assert r.returncode != 0 and "invalid framework name" in r.stderr, r.stderr


def main():
    args = sys.argv[1:]
    keep_going = False
    for arg in args:
        if arg == "--keep-going":
            keep_going = True
        elif arg in ("-h", "--help"):
            print("usage: test_cfpkg.py [--keep-going]")
            return 0
        else:
            print(f"unknown argument: {arg}", file=sys.stderr)
            return 2
    if not CFPKG.is_file():
        print(f"missing cfpkg binary: {CFPKG} (run: make cfpkg)", file=sys.stderr)
        return 1
    tests = [
        test_import_swiftpm,
        test_import_swiftpm_sources,
        test_c_chapel_sources,
        test_mixed_frontend_sources,
        test_frameworks,
        test_version,
        test_help,
        test_help_command,
        test_import_command,
        test_import_v,
        test_import_cpan,
        test_kernel_tools,
        test_pie_absolute_fold_and_regparm,
        test_code16_assembler,
        test_asm_altinstr_and_encodings,
        test_repro_date_macros,
        test_struct_return_by_value,
        test_code16gcc_c,
        test_code16_branch_relax_and_indirect_call_prefix,
        test_elf32_local_only_symtab_sh_info,
        test_elf32_named_sections,
        test_asm_metadata_not_in_rodata,
        test_internal_ld,
        test_asm_suffix_prefix_audit,
        test_watch_providers,
        test_build_watch,
        test_watch_build_script_input,
        test_watch_workspace_members,
        test_no_arguments,
        test_unknown_command,
        test_unknown_option,
        test_extra_arguments,
        test_selftest,
        test_new_build_run_clean,
        test_new_existing_path_fails,
        test_init_preserves_source,
        test_scaffold_variants,
        test_manifest_precedence,
        test_build_from_subdirectory,
        test_build_failures,
        test_cargo_toolchain,
        test_make_toolchain,
        test_external_toolchains,
        test_rust_source_sysroot,
        test_rust_macro_crate_origin,
        test_large_dependency_feature_table,
        test_scoped_dependency_aliases,
        test_multiple_dependency_versions,
        test_path_dependencies_and_crate_namespaces,
        test_feature_query,
        test_check_features,
        test_frontend_check_driver_options,
        test_frontend_loop_tool_and_diagnostics,
        test_frontend_loop_focused_crate_graph,
        test_dev_check_reuses_but_does_not_write_check_cache,
        test_split_failure_retry_policy_and_failed_object_cache,
        test_frontend_loop_result_cache,
        test_check_failure_and_dev_success_result_cache,
        test_parallel_split_object_builds,
        test_test_artifact_isolation,
        test_python_test_discovery,
        test_large_test_listing,
        test_test_harness,
        test_embedded_rust_targets,
        test_targets_wasm_and_verilog,
        test_declared_inputs,
        test_ignored_build_outputs,
        test_cache_lockfile_and_dep_rebuild,
        test_compiler_content_change,
        test_graph_and_check_cache,
        test_assume_deps_checked_and_failure_progress,
        test_workspace_restore_failure,
        test_workspaces,
        test_multiple_binary_targets,
        test_mixed_library_and_binary_package,
        test_workspace_target_filters,
        test_dependency_renames_and_aliases,
        test_optional_dependencies_and_features,
        test_dependency_feature_propagation,
        test_weak_dependency_features,
        test_workspace_default_members,
        test_tree_and_metadata,
        test_add_and_remove_commands,
        test_dist,
        test_distcheck,
        test_package_archive,
        test_package_workspace,
        test_install_command,
        test_install_workspace_and_archive,
        test_rust_library_metadata_artifacts,
        test_cfg_include_dependency,
        test_host_build_dependencies,
        test_build_scripts,
        test_build_script_cache_and_rerun_directives,
        test_env_macro_and_rustc_env,
        test_import_cargo_basic,
        test_import_cargo_inherited_options,
        test_import_cargo_workspace,
        test_import_cargo_unsupported_and_best_effort,
        test_import_cargo_multiple_and_mixed_targets,
        test_import_cargo_dependency_features,
        test_import_cargo_target_specific_deps_and_default_members,
        test_import_cargo_build_scripts,
        test_vendor_registry_dependencies,
        test_manifest_source_validation,
        test_cfpkg_home_and_cargo_cache_fallback,
        test_crate_archive_registry_dependencies,
        test_crate_archive_security,
        test_dependency_feature_union_across_repeated_edges,
        test_self_dev_dependency_is_ignored,
        test_lock_graph_renamed_dependency_avoids_crate_name_collision,
        test_external_target_dependency_and_implicit_feature,
        test_proc_macro_path_dependency_is_skipped,
        test_online_registry_fetch,
        test_per_crate_cfg_scoping,
        test_publish_fetch_update_local_registry,
        test_network_git_fetch_via_git_wrapper,
        test_registry_checksum_and_symlink_security,
        test_external_crate_features_and_workspace_vendor,
        test_local_git_dependencies,
        test_import_cargo_registry_and_git_build,
        test_examples_cfpkg_demo,
        test_examples_cargo_import_demo,
        test_profile_options,
        test_all_frontend_providers,
        test_cfperl_modules,
        test_pkg_config,
        test_polyglot_native_package,
        test_cfabric_override_and_run_args,
    ]
    passed = []
    failed = []
    for test in tests:
        try:
            test()
        except Exception as exc:
            if not keep_going:
                raise
            traceback.print_exc()
            print(f"FAIL - {test.__name__}: {exc}")
            failed.append(test.__name__)
            continue
        print(f"ok - {test.__name__}")
        passed.append(test.__name__)
    if failed:
        print(f"cfpkg tests: {len(passed)} passed, {len(failed)} failed")
        for name in failed:
            print(f"  FAIL {name}")
        return 1
    print(f"cfpkg tests: {len(passed)} passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
