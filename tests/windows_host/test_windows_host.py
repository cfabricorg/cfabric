#!/usr/bin/env python3
"""Smoke/regression tests for the Windows-hosted CFabric toolchain.

Builds of `cfabric.exe` and `cfpkg.exe` are run under Wine.  The suite also
self-hosts: the Windows-hosted compiler relinks its own C sources into a new
PE image, and that fresh image compiles and runs a Windows executable.

Set CF_WINE to select a Wine binary.  Set CF_WINE_KERNEL_SRC to a configured
Linux source tree to additionally run the full cfpkg kernel build.
"""
import argparse
import gzip
import os
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))


def find_wine():
    cand = os.environ.get("CF_WINE")
    if cand:
        return cand
    for name in ("wine", "wine64"):
        p = shutil.which(name)
        if p:
            return p
    return None


def run(cmd, cwd=None, timeout=300, env=None):
    e = os.environ.copy()
    e.setdefault("WINEDEBUG", "-all")
    e["CF_WIN_MSVCRT"] = "1"
    if env:
        e.update(env)
    return subprocess.run(cmd, cwd=cwd, timeout=timeout, env=e,
                          capture_output=True, text=True)


def check(cond, msg, proc=None):
    if cond:
        return True
    print("  [FAIL] " + msg)
    if proc is not None:
        out = (proc.stdout or "") + (proc.stderr or "")
        if out.strip():
            print("         " + out.strip().replace("\n", "\n         ")[:2000])
    return False


def wine_path(path):
    return "Z:" + os.path.abspath(path).replace("\\", "/")


def elf_machine(data):
    if len(data) < 20 or data[:4] != b"\x7fELF":
        return None, None
    return data[4], struct.unpack_from("<H", data, 18)[0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cfabric", default=os.path.join(ROOT, "build", "windows-host", "cfabric.exe"))
    ap.add_argument("--cfpkg", default=os.path.join(ROOT, "build", "windows-host", "cfpkg.exe"))
    ap.add_argument("--sources", default="")
    ap.add_argument("--flags", default="")
    args = ap.parse_args()

    wine = find_wine()
    if not wine:
        print("[SKIP] Wine is not installed")
        return 0
    cfabric = os.path.abspath(args.cfabric)
    cfpkg = os.path.abspath(args.cfpkg)
    fails = 0
    for path in (cfabric, cfpkg):
        if not os.path.exists(path):
            print("[FAIL] missing Windows-host binary: " + path)
            return 1

    flags = shlex.split(args.flags)
    sources = args.sources.split()
    if not sources:
        print("[FAIL] --sources is required for the self-host rebuild")
        return 1

    with tempfile.TemporaryDirectory(prefix="cf-win-host-") as td:
        # Basic Windows-hosted compiler smoke: version and PE executable run.
        p = run([wine, cfabric, "--version"], cwd=td)
        fails += not check(p.returncode == 0 and "cfabric" in p.stdout,
                           "cfabric.exe --version", p)
        open(os.path.join(td, "hello.c"), "w").write(
            '#include <stdio.h>\nint main(void){ printf("hello from cfabric.exe\\n"); return 0; }\n')
        p = run([wine, cfabric, "--target=x86_64-windows", "--grow-buffers",
                 "--exe", "-o", "hello.exe", "hello.c"], cwd=td)
        fails += not check(p.returncode == 0 and os.path.exists(os.path.join(td, "hello.exe")),
                           "Windows cfabric.exe compiles/link hello.exe", p)
        p = run([wine, "hello.exe"], cwd=td)
        fails += not check(p.returncode == 0 and "hello from cfabric.exe" in p.stdout,
                           "generated PE executable runs under Wine", p)

        # Cross-target Linux objects (kernel build prerequisite).
        open(os.path.join(td, "mini.c"), "w").write(
            "int add(int a, int b) { return a + b; }\n")
        p = run([wine, cfabric, "--target=x86_64-linux", "--grow-buffers",
                 "-c", "mini.c", "-o", "mini64.o"], cwd=td)
        data = open(os.path.join(td, "mini64.o"), "rb").read() if os.path.exists(os.path.join(td, "mini64.o")) else b""
        cls, mach = elf_machine(data)
        fails += not check(p.returncode == 0 and cls == 2 and mach == 62,
                           "Windows cfabric.exe emits x86_64 ELF relocatable", p)
        p = run([wine, cfabric, "--arch=i386", "--target=i386-linux", "--grow-buffers",
                 "-c", "mini.c", "-o", "mini32.o"], cwd=td)
        data = open(os.path.join(td, "mini32.o"), "rb").read() if os.path.exists(os.path.join(td, "mini32.o")) else b""
        cls, mach = elf_machine(data)
        fails += not check(p.returncode == 0 and cls == 1 and mach == 3,
                           "Windows cfabric.exe emits i386 ELF relocatable", p)

        # Preprocess a standalone assembly file (used for kernel .S inputs).
        open(os.path.join(td, "pre.S"), "w").write(
            "#define VAL 7\n.globl pre_func\npre_func:\n\t.long VAL\n")
        p = run([wine, cfabric, "--target=x86_64-linux", "--grow-buffers",
                 "-E", "-P", "-o", "pre.i", "pre.S"], cwd=td)
        out_s = os.path.join(td, "pre.i")
        ok = p.returncode == 0 and os.path.exists(out_s) and ".long 7" in open(out_s).read()
        fails += not check(ok, "Windows cfabric.exe preprocesses .S", p)

        # Self-host: relink the compiler with itself, then use the product.
        self_out_dir = os.path.join(ROOT, "build", "windows-host")
        os.makedirs(self_out_dir, exist_ok=True)
        self_exe = os.path.join(self_out_dir, "self-cfabric.exe")
        try:
            os.remove(self_exe)
        except FileNotFoundError:
            pass
        rel_self = os.path.relpath(self_exe, ROOT).replace("\\", "/")
        cmd = [wine, cfabric] + flags + ["--link", "-o", rel_self] + sources
        p = run(cmd, cwd=ROOT, timeout=600)
        if p.returncode != 0:
            fails += not check(False, "Windows cfabric.exe self-host relink", p)
        else:
            p = run([wine, self_exe, "--version"], cwd=td)
            fails += not check(p.returncode == 0 and "cfabric" in p.stdout,
                               "self-hosted cfabric.exe --version", p)
            p = run([wine, self_exe, "--target=x86_64-windows", "--grow-buffers",
                     "--exe", "-o", "hello2.exe", "hello.c"], cwd=td)
            fails += not check(p.returncode == 0, "self-hosted compiler links hello2.exe", p)
            p = run([wine, "hello2.exe"], cwd=td)
            fails += not check(p.returncode == 0 and "hello from cfabric.exe" in p.stdout,
                               "PE built by self-hosted compiler runs", p)

        # cfpkg under Wine: version + a pure kernel tool.
        p = run([wine, cfpkg, "--version"], cwd=td)
        fails += not check(p.returncode == 0 and "cfpkg" in p.stdout,
                           "cfpkg.exe --version", p)
        blob = bytes(range(256)) * 17
        open(os.path.join(td, "input.bin"), "wb").write(blob)
        p = run([wine, cfpkg, "kernel", "tool", "gzip", "input.bin", "input.bin.gz"], cwd=td)
        gz = os.path.join(td, "input.bin.gz")
        ok = p.returncode == 0 and os.path.exists(gz)
        if ok:
            raw = open(gz, "rb").read()
            ok = raw[:2] == b"\x1f\x8b" and gzip.decompress(raw) == blob
        fails += not check(ok, "cfpkg.exe kernel tool gzip round-trips", p)

        kernel_src = os.environ.get("CF_WINE_KERNEL_SRC")
        if kernel_src:
            log_path = os.path.join(td, "kernel-build.log")
            e = os.environ.copy()
            e.setdefault("WINEDEBUG", "-all")
            e["CF_WIN_MSVCRT"] = "1"
            with open(log_path, "w") as logf:
                kp = subprocess.run([wine, cfpkg, "kernel", "linux", "build",
                                     wine_path(kernel_src)],
                                    cwd=ROOT, timeout=2400, env=e,
                                    stdout=logf, stderr=subprocess.STDOUT)
            if kp.returncode != 0:
                try:
                    with open(log_path, "rb") as f:
                        f.seek(0, os.SEEK_END)
                        f.seek(max(0, f.tell() - 4000))
                        tail = f.read().decode(errors="replace")
                except OSError:
                    tail = ""
                print("  [FAIL] cfpkg.exe kernel linux build %s" % kernel_src)
                print("         " + tail.replace("\n", "\n         "))
                fails += 1

    if fails:
        print("test_windows_host: %d failure(s)" % fails)
        return 1
    print("test_windows_host: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
