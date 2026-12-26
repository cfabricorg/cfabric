#!/usr/bin/env python3
"""Windows ARM64 and IA-32 PE32+/PE32 and COFF generation.

ARM64 images/objects are validated structurally with llvm-readobj (there is no
practical Windows ARM64 user-mode runner on the development hosts).  IA-32
PE32 executables, multi-TU links and DLL hosts are executed under Wine when a
32-bit-capable (WoW64) Wine is available; otherwise they are reported as
structure-only and skipped cleanly.
"""
import os
import shlex
import struct
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")
READOBJ = shutil.which("llvm-readobj")
if not READOBJ and os.path.exists("/opt/homebrew/opt/llvm/bin/llvm-readobj"):
    READOBJ = "/opt/homebrew/opt/llvm/bin/llvm-readobj"
def wine_candidates():
    override = os.environ.get("CF_WINE")
    if override:
        return [override]
    out = []
    for name in ("wine", "wine64"):
        path = shutil.which(name)
        if path and path not in out:
            out.append(path)
    return out


WINE_CANDIDATES = wine_candidates()


def run(cmd, **kw):
    kw.setdefault("cwd", ROOT)
    kw.setdefault("timeout", 60)
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def build(td, target, extra, source, out, env):
    sp = os.path.join(td, out + ".c")
    with open(sp, "w") as f:
        f.write(source)
    ep = os.path.join(td, out)
    r = run([CF, "--target=" + target, *extra, "-o", ep, sp], env=env)
    assert r.returncode == 0, (target, r.stderr)
    return ep


def check_linked_tls(td, env):
    # Both files start with the same local at offset zero. The final unit
    # has no TLS and must leave the preceding templates intact.
    units = []
    for name, value in (("first", 11), ("second", 22), ("main", None)):
        path = os.path.join(td, name + ".c")
        units.append(path)
        with open(path, "w") as f:
            if value:
                f.write(f"static __thread int local = {value};\n"
                        f"int {name}(void) {{ return local; }}\n")
            else:
                f.write("extern int first(void); extern int second(void);\n"
                        "int main(void) { return first() != 11 || second() != 22; }\n")
    ptr = os.path.join(td, "pointer.c")
    with open(ptr, "w") as f:
        f.write("int g; __thread int *p = &g; int main(void) { return p != &g; }\n")

    for arch in ("i386", "x86_64", "aarch64"):
        cmd = [CF, "--target=" + arch + "-windows"]
        exe = os.path.join(td, arch + "-linked-tls.exe")
        r = run(cmd + ["--link", "-o", exe, *units], env=env)
        assert r.returncode == 0, (arch, r.stderr)
        with open(exe, "rb") as f:
            raw = f.read()
        coff = struct.unpack_from("<I", raw, 0x3c)[0] + 4
        sections = {}
        start = coff + 20 + struct.unpack_from("<H", raw, coff + 16)[0]
        for i in range(struct.unpack_from("<H", raw, coff + 2)[0]):
            name, size, _, _, off = struct.unpack_from("<8sIIII", raw, start + i * 40)
            sections[name.rstrip(b"\0")] = raw[off:off + size]
        tls, text = sections[b".tls"], sections[b".text"]
        offsets = [tls.index(struct.pack("<I", value)) for value in (11, 22)]
        for offset in offsets:
            assert offset % 4 == 0, (arch, offset)
            if arch == "aarch64":
                # movz/movk w16, offset; add x0, x0, x16
                access = struct.pack("<III", 0x52800010 | (offset << 5), 0x72a00010, 0x8b100000)
            elif arch == "i386":
                access = bytes.fromhex("8b048805") + struct.pack("<I", offset)
            else:
                access = bytes.fromhex("488b04c84805") + struct.pack("<I", offset)
            assert access in text, (arch, offset)
        for args, inputs in [(["-c"], units[:1]), (["--exe"], [ptr])]:
            r = run(cmd + args + ["-o", os.path.join(td, "bad"), *inputs], env=env)
            assert r.returncode and "TLS" in r.stderr, (arch, args, r.stderr)
        if arch != "aarch64":
            for args, inputs in [(["-shared"], units[:1]),
                                 (["--link", "-shared"], units[:2])]:
                r = run(cmd + args + ["-o", os.path.join(td, "ok.dll"), *inputs], env=env)
                assert r.returncode == 0, (arch, args, r.stderr)
    print("[PASS] Windows PE linked TLS offsets and unsupported output diagnostics")


def main():
    if not READOBJ:
        print("[SKIP] llvm-readobj is not available")
        return 0
    env = dict(os.environ, PATH="/nonexistent", CF_WIN_MSVCRT="1")
    hello = ('#include <stdio.h>\nint main(void) {\n'
             '    printf("hi %d %.2f\\n", 42, 3.5);\n    return 0;\n}\n')
    lib = 'int g = 4;\nint add(int a, int b) {\n    return a + b + g;\n}\n'
    other = ('extern int add(int, int);\nint main(void) {\n'
             '    return add(20, 22) - 46;\n}\n')
    with tempfile.TemporaryDirectory() as td:
        check_linked_tls(td, env)
        # ARM64 structural checks.
        exe = build(td, "aarch64-windows", ["--exe"], hello, "arm64.exe", env)
        r = run([READOBJ, "--file-headers", "--coff-imports", exe])
        assert r.returncode == 0, r.stderr
        assert "IMAGE_FILE_MACHINE_ARM64" in r.stdout
        assert "printf" in r.stdout and "ExitProcess" in r.stdout
        dll = build(td, "aarch64-windows", ["-shared"], lib, "arm64.dll", env)
        r = run([READOBJ, "--coff-exports", dll])
        assert r.returncode == 0 and "Name: add" in r.stdout and "Name: g" in r.stdout
        obj = build(td, "aarch64-windows", ["-c"], hello, "arm64.obj", env)
        r = run([READOBJ, "--file-headers", "--relocations", "--symbols", obj])
        assert r.returncode == 0, r.stderr
        assert "IMAGE_FILE_MACHINE_ARM64" in r.stdout
        assert "IMAGE_REL_ARM64_BRANCH26" in r.stdout
        assert "Name: main" in r.stdout and "Name: printf" in r.stdout
        bss = build(td, "aarch64-windows", ["-c"],
                    "static int cells[20]; int next(void){return ++cells[0];}", "bss.obj", env)
        r = run([READOBJ, "--sections", "--symbols", bss])
        assert r.returncode == 0 and "Section: .bss (4)" in r.stdout, r.stdout
        multi = os.path.join(td, "arm64multi.exe")
        a = os.path.join(td, "arm64_lib.c")
        b = os.path.join(td, "arm64_main.c")
        with open(a, "w") as f: f.write(lib)
        with open(b, "w") as f: f.write(other)
        r = run([CF, "--target=aarch64-windows", "--link", "-o", multi, a, b], env=env)
        assert r.returncode == 0, r.stderr
        r = run([READOBJ, "--file-headers", "--coff-imports", multi])
        assert "IMAGE_FILE_MACHINE_ARM64" in r.stdout and "ExitProcess" in r.stdout
        arm_tls_src = ('#include <stdio.h>\n'
                       '__thread int t = 5;\n'
                       'static int bump(void) { static __thread int l = 30; return ++l; }\n'
                       'int main(void) { t += 3; printf("tls %d %d\\n", t, bump()); '
                       'return t != 8; }\n')
        arm_tls = build(td, "aarch64-windows", ["--exe"], arm_tls_src, "arm64tls.exe", env)
        r = run([READOBJ, "--file-headers", "--sections", arm_tls])
        assert r.returncode == 0 and "IMAGE_FILE_MACHINE_ARM64" in r.stdout, r.stderr
        assert "Name: .tls" in r.stdout, r.stdout
        raw = open(arm_tls, "rb").read()
        pe = int.from_bytes(raw[0x3C:0x40], "little"); coff = pe + 4; opt = coff + 20
        tls_rva = int.from_bytes(raw[opt + 112 + 9 * 8:opt + 112 + 9 * 8 + 4], "little")
        tls_sz = int.from_bytes(raw[opt + 112 + 9 * 8 + 4:opt + 112 + 9 * 8 + 8], "little")
        assert tls_rva and tls_sz == 40, (hex(tls_rva), tls_sz)
        print("[PASS] Windows ARM64 PE TLS directory structure")

        # IA-32 structural + Wine execution.
        x86 = build(td, "i386-windows", ["--exe"], hello, "i386.exe", env)
        r = run([READOBJ, "--file-headers", "--coff-imports", x86])
        assert r.returncode == 0, r.stderr
        assert "IMAGE_FILE_MACHINE_I386" in r.stdout
        assert "printf" in r.stdout and "ExitProcess" in r.stdout
        xobj = build(td, "i386-windows", ["-c"], hello, "i386.obj", env)
        r = run([READOBJ, "--file-headers", "--symbols", "--relocations", xobj])
        assert r.returncode == 0, r.stderr
        assert "IMAGE_FILE_MACHINE_I386" in r.stdout
        assert "IMAGE_REL_I386_REL32" in r.stdout
        assert "Name: _main" in r.stdout and "Name: _printf" in r.stdout
        xdll = build(td, "i386-windows", ["-shared"], lib, "i386.dll", env)
        r = run([READOBJ, "--file-headers", "--coff-exports", "--coff-basereloc", xdll])
        assert r.returncode == 0 and "IMAGE_FILE_DLL" in r.stdout
        assert "Name: add" in r.stdout and "NAME: g" not in r.stdout
        assert "Name: g" in r.stdout and "HIGHLOW" in r.stdout
        xmulti = os.path.join(td, "i386multi.exe")
        a = os.path.join(td, "i386_lib.c")
        b = os.path.join(td, "i386_main.c")
        with open(a, "w") as f: f.write(lib)
        with open(b, "w") as f: f.write(other)
        r = run([CF, "--target=i386-windows", "--link", "-o", xmulti, a, b], env=env)
        assert r.returncode == 0, r.stderr
        r = run([CF, "--target=i386-windows", "--link", "--gc-functions", "-o", xmulti, a, b], env=env)
        assert r.returncode == 0, r.stderr
        assert "IMAGE_FILE_MACHINE_I386" in run([READOBJ, "--file-headers", xmulti]).stdout
        tls_src = ('#include <stdio.h>\n'
                   '__thread int t = 5;\n'
                   'static _Thread_local int z;\n'
                   'static int bump(void) { static __thread int l = 30; return ++l; }\n'
                   'int main(void) { t += 3; z = 4; int a = bump(), b = bump(); '
                   'printf("tls %d %d %d %d\\n", t, z, a, b); '
                   'return t != 8 || z != 4 || a != 31 || b != 32; }\n')
        xtls = build(td, "i386-windows", ["--exe"], tls_src, "i386tls.exe", env)
        r = run([READOBJ, "--file-headers", xtls])
        assert r.returncode == 0 and "IMAGE_FILE_MACHINE_I386" in r.stdout
        raw = open(xtls, "rb").read()
        pe = int.from_bytes(raw[0x3C:0x40], "little"); coff = pe + 4
        opt = coff + 20
        tls_rva = int.from_bytes(raw[opt + 96 + 9 * 8:opt + 96 + 9 * 8 + 4], "little")
        tls_sz = int.from_bytes(raw[opt + 96 + 9 * 8 + 4:opt + 96 + 9 * 8 + 8], "little")
        assert tls_rva and tls_sz == 24, (hex(tls_rva), tls_sz)
        print("[PASS] Windows ARM64 PE32+/COFF structure (exe, DLL, object, multi-TU)")
        print("[PASS] Windows IA-32 PE32/COFF structure (exe, DLL, object, multi-TU)")
        print("[PASS] Windows IA-32 PE32 TLS directory structure")

        wine = None
        for cand in WINE_CANDIDATES:
            try:
                probe = run([cand, x86], env=dict(os.environ, WINEDEBUG="-all"), timeout=45)
            except Exception:
                continue
            if probe.returncode == 0 and probe.stdout.replace("\r\n", "\n") == "hi 42 3.50\n":
                wine = cand
                break
        if wine:
            pt = run([wine, xtls], env=dict(os.environ, WINEDEBUG="-all"))
            assert pt.returncode == 0 and pt.stdout.replace("\r\n", "\n") == "tls 8 4 31 32\n", (pt.stdout, pt.stderr)
            p = run([wine, xmulti], env=dict(os.environ, WINEDEBUG="-all"))
            assert p.returncode == 0, p.returncode
            host = build(td, "i386-windows", ["--exe"],
                         'extern void *LoadLibraryA(const char *);\n'
                         'extern void *GetProcAddress(void *, const char *);\n'
                         'extern int printf(const char *, ...);\n'
                         'int main(void) {\n'
                         '    void *h = LoadLibraryA("i386.dll");\n'
                         '    if (!h) return 1;\n'
                         '    int (*add)(int, int) = (int (*)(int, int))GetProcAddress(h, "add");\n'
                         '    if (!add) return 2;\n'
                         '    int r = add(2, 3);\n'
                         '    printf("dll=%d\\n", r);\n'
                         '    return r != 9;\n'
                         '}\n', "i386host.exe", env)
            p = run([wine, host], cwd=td, env=dict(os.environ, WINEDEBUG="-all"))
            assert p.returncode == 0 and p.stdout.replace("\r\n", "\n") == "dll=9\n", (p.stdout, p.stderr)
            rich = build(td, "i386-windows", ["--exe"],
                         '#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n'
                         'static int cmp(const void *a, const void *b) {\n'
                         '    return *(const int *)a - *(const int *)b;\n}\n'
                         'int main(void) {\n'
                         '    int v[4] = {4, 1, 3, 2};\n'
                         '    qsort(v, 4, sizeof(int), cmp);\n'
                         '    char *p = malloc(16);\n'
                         '    if (!p) return 1;\n'
                         '    strcpy(p, "win32");\n'
                         '    printf("%s %d %d\\n", p, v[0], v[3]);\n'
                         '    free(p);\n'
                         '    return 0;\n'
                         '}\n', "i386rich.exe", env)
            p = run([wine, rich], cwd=td, env=dict(os.environ, WINEDEBUG="-all"))
            assert p.returncode == 0 and p.stdout.replace("\r\n", "\n") == "win32 1 4\n", (p.stdout, p.stderr)
            print(f"[PASS] Windows IA-32 executables, multi-TU, DLL host and libc calls executed under Wine ({wine})")
        elif WINE_CANDIDATES:
            print("[SKIP] Windows IA-32 execution under Wine (no 32-bit/WoW64 support in available Wine)")
        else:
            print("[SKIP] Windows IA-32 execution under Wine (Wine not installed)")

        # Optional Windows ARM64 execution hook.  Point CF_WIN_ARM64_RUNNER at
        # a script/command that boots a Windows ARM64 image under QEMU, copies
        # the executable into the guest, runs it, and prints its stdout.  The
        # executable path is appended as the final argument.
        arm_runner = os.environ.get("CF_WIN_ARM64_RUNNER")
        if arm_runner:
            p = run(shlex.split(arm_runner) + [exe], timeout=360)
            if p.returncode == 77:
                print("[SKIP] Windows ARM64 execution (runner assets unavailable)")
            else:
                assert p.returncode == 0, (p.returncode, p.stdout[-500:], p.stderr[-500:])
                assert p.stdout.replace("\r\n", "\n") == "hi 42 3.50\n", p.stdout[-500:]
                print(f"[PASS] Windows ARM64 execution via CF_WIN_ARM64_RUNNER ({arm_runner})")
        else:
            print("[SKIP] Windows ARM64 execution (structural PE/COFF checks only; "
                  "set CF_WIN_ARM64_RUNNER to a Windows ARM64 QEMU harness to execute)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
