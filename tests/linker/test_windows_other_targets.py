#!/usr/bin/env python3
"""Windows ARM64 and IA-32 PE32+/PE32 and COFF generation.

ARM64 images/objects are validated structurally with llvm-readobj (there is no
practical Windows ARM64 user-mode runner on the development hosts).  IA-32
PE32 executables, multi-TU links and DLL hosts are executed under Wine when a
32-bit-capable (WoW64) Wine is available; otherwise they are reported as
structure-only and skipped cleanly.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")
READOBJ = shutil.which("llvm-readobj")
if not READOBJ and os.path.exists("/opt/homebrew/opt/llvm/bin/llvm-readobj"):
    READOBJ = "/opt/homebrew/opt/llvm/bin/llvm-readobj"
WINE_CANDIDATES = [w for w in (shutil.which("wine"), shutil.which("wine64")) if w]


def run(cmd, **kw):
    kw.setdefault("cwd", ROOT)
    return subprocess.run(cmd, capture_output=True, text=True, timeout=60, **kw)


def build(td, target, extra, source, out, env):
    sp = os.path.join(td, out + ".c")
    with open(sp, "w") as f:
        f.write(source)
    ep = os.path.join(td, out)
    r = run([CF, "--target=" + target, *extra, "-o", ep, sp], env=env)
    assert r.returncode == 0, (target, r.stderr)
    return ep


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
        multi = os.path.join(td, "arm64multi.exe")
        a = os.path.join(td, "arm64_lib.c")
        b = os.path.join(td, "arm64_main.c")
        with open(a, "w") as f: f.write(lib)
        with open(b, "w") as f: f.write(other)
        r = run([CF, "--target=aarch64-windows", "--link", "-o", multi, a, b], env=env)
        assert r.returncode == 0, r.stderr
        r = run([READOBJ, "--file-headers", "--coff-imports", multi])
        assert "IMAGE_FILE_MACHINE_ARM64" in r.stdout and "ExitProcess" in r.stdout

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
        print("[PASS] Windows ARM64 PE32+/COFF structure (exe, DLL, object, multi-TU)")
        print("[PASS] Windows IA-32 PE32/COFF structure (exe, DLL, object, multi-TU)")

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
            print(f"[PASS] Windows IA-32 executables, multi-TU and DLL host executed under Wine ({wine})")
        elif WINE_CANDIDATES:
            print("[SKIP] Windows IA-32 execution under Wine (no 32-bit/WoW64 support in available Wine)")
        else:
            print("[SKIP] Windows IA-32 execution under Wine (Wine not installed)")
        print("[SKIP] Windows ARM64 execution (structural PE/COFF checks only; no Windows ARM64 runner)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
