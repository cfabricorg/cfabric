#!/usr/bin/env python3
"""Smoke/regression tests for the Windows-hosted CFabric toolchain.

Builds of `cfabric.exe` and `cfpkg.exe` are run under Wine when it is
available, or natively through WSL interop on a WSL host.  The suite also
self-hosts: the Windows-hosted compiler relinks its own C sources into a new
PE image, and that fresh image compiles and runs a Windows executable.

Set CF_WINE to select a Wine binary.  Set CF_WIN_KERNEL_SRC (or the older
CF_WINE_KERNEL_SRC) to a configured Linux source tree to additionally run the
full cfpkg kernel build.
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

RUNNER = None
WINE = None


def find_wine():
    cand = os.environ.get("CF_WINE")
    if cand:
        return cand
    for name in ("wine", "wine64"):
        p = shutil.which(name)
        if p:
            return p
    return None


def wsl_interop_available():
    try:
        with open("/proc/sys/fs/binfmt_misc/WSLInterop", "r") as f:
            return "enabled" in f.read()
    except OSError:
        return False


def runner_env(extra=None):
    e = os.environ.copy()
    e["CF_WIN_MSVCRT"] = "1"
    if RUNNER == "wine":
        e.setdefault("WINEDEBUG", "-all")
    else:
        parts = [p for p in e.get("WSLENV", "").split(":") if p]
        if "CF_WIN_MSVCRT" not in parts:
            parts.append("CF_WIN_MSVCRT")
        e["WSLENV"] = ":".join(parts)
    if extra:
        e.update(extra)
    return e


def tool_cmd(exe, *args):
    if RUNNER == "wine":
        return [WINE, exe] + list(args)
    return [exe] + list(args)


def run(cmd, cwd=None, timeout=300, env=None):
    return subprocess.run(cmd, cwd=cwd, timeout=timeout, env=runner_env(env),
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


def win_path(path):
    path = os.path.abspath(path)
    if RUNNER == "wine":
        return "Z:" + path.replace("\\", "/")
    return subprocess.run(["wslpath", "-w", path], capture_output=True,
                          text=True, check=True).stdout.strip()


def prepare_exe(path):
    if RUNNER == "wsl" and os.path.exists(path):
        os.chmod(path, os.stat(path).st_mode | 0o111)


def elf_machine(data):
    if len(data) < 20 or data[:4] != b"\x7fELF":
        return None, None
    return data[4], struct.unpack_from("<H", data, 18)[0]


def main():
    global RUNNER, WINE
    ap = argparse.ArgumentParser()
    ap.add_argument("--cfabric", default=os.path.join(ROOT, "build", "windows-host", "cfabric.exe"))
    ap.add_argument("--cfpkg", default=os.path.join(ROOT, "build", "windows-host", "cfpkg.exe"))
    ap.add_argument("--sources", default="")
    ap.add_argument("--flags", default="")
    args = ap.parse_args()

    WINE = find_wine()
    if WINE:
        RUNNER = "wine"
    elif wsl_interop_available():
        RUNNER = "wsl"
    else:
        print("[SKIP] Wine is not installed and WSL interop is unavailable")
        return 0
    cfabric = os.path.abspath(args.cfabric)
    cfpkg = os.path.abspath(args.cfpkg)
    fails = 0
    for path in (cfabric, cfpkg):
        if not os.path.exists(path):
            print("[FAIL] missing Windows-host binary: " + path)
            return 1
        prepare_exe(path)

    flags = shlex.split(args.flags)
    sources = args.sources.split()
    if not sources:
        print("[FAIL] --sources is required for the self-host rebuild")
        return 1

    with tempfile.TemporaryDirectory(prefix="cf-win-host-") as td:
        # Basic Windows-hosted compiler smoke: version and PE executable run.
        p = run(tool_cmd(cfabric, "--version"), cwd=td)
        fails += not check(p.returncode == 0 and "cfabric" in p.stdout,
                           "cfabric.exe --version", p)
        open(os.path.join(td, "hello.c"), "w").write(
            '#include <stdio.h>\nint main(void){ printf("hello from cfabric.exe\\n"); return 0; }\n')
        hello_exe = os.path.join(td, "hello.exe")
        p = run(tool_cmd(cfabric, "--target=x86_64-windows", "--grow-buffers",
                         "--exe", "-o", "hello.exe", "hello.c"), cwd=td)
        fails += not check(p.returncode == 0 and os.path.exists(hello_exe),
                           "Windows cfabric.exe compiles/link hello.exe", p)
        prepare_exe(hello_exe)
        p = run(tool_cmd(hello_exe), cwd=td)
        fails += not check(p.returncode == 0 and "hello from cfabric.exe" in p.stdout,
                           "generated PE executable runs natively", p)

        # setjmp/longjmp: the Windows x64 CRT saves rdx as the SEH frame
        # pointer; the compiler must pass 0 so longjmp takes its direct path.
        open(os.path.join(td, "jump.c"), "w").write(
            "#include <stdio.h>\n#include <setjmp.h>\n"
            "static jmp_buf jb;\n"
            "int main(void) {\n"
            "    int r = setjmp(jb);\n"
            "    if (r == 0) longjmp(jb, 7);\n"
            "    printf(\"returned %d\\n\", r);\n"
            "    return r == 7 ? 0 : 1;\n"
            "}\n")
        jump_exe = os.path.join(td, "jump.exe")
        p = run(tool_cmd(cfabric, "--target=x86_64-windows", "--grow-buffers",
                         "--exe", "-o", "jump.exe", "jump.c"), cwd=td)
        fails += not check(p.returncode == 0 and os.path.exists(jump_exe),
                           "Windows cfabric.exe compiles/link setjmp/longjmp", p)
        prepare_exe(jump_exe)
        p = run(tool_cmd(jump_exe), cwd=td)
        fails += not check(p.returncode == 0 and "returned 7" in p.stdout,
                           "setjmp/longjmp executable runs natively", p)

        # Cross-target Linux objects (kernel build prerequisite).
        open(os.path.join(td, "mini.c"), "w").write(
            "int add(int a, int b) { return a + b; }\n")
        p = run(tool_cmd(cfabric, "--target=x86_64-linux", "--grow-buffers",
                         "-c", "mini.c", "-o", "mini64.o"), cwd=td)
        data = open(os.path.join(td, "mini64.o"), "rb").read() if os.path.exists(os.path.join(td, "mini64.o")) else b""
        cls, mach = elf_machine(data)
        fails += not check(p.returncode == 0 and cls == 2 and mach == 62,
                           "Windows cfabric.exe emits x86_64 ELF relocatable", p)
        p = run(tool_cmd(cfabric, "--arch=i386", "--target=i386-linux", "--grow-buffers",
                         "-c", "mini.c", "-o", "mini32.o"), cwd=td)
        data = open(os.path.join(td, "mini32.o"), "rb").read() if os.path.exists(os.path.join(td, "mini32.o")) else b""
        cls, mach = elf_machine(data)
        fails += not check(p.returncode == 0 and cls == 1 and mach == 3,
                           "Windows cfabric.exe emits i386 ELF relocatable", p)

        # Unused static inline asm is pruned even when the IA-32 encoder
        # cannot represent it.  This pulls the frontend's soft-failure
        # setjmp/longjmp path through the Windows-hosted compiler.
        open(os.path.join(td, "prune.c"), "w").write(
            "static inline void unused_asm(void) { __asm__(\"bogusinst\"); }\n"
            "int add(int a, int b) { return a + b; }\n")
        p = run(tool_cmd(cfabric, "--arch=i386", "--target=i386-linux",
                         "--grow-buffers", "-c", "prune.c", "-o", "prune.o"), cwd=td)
        data = open(os.path.join(td, "prune.o"), "rb").read() if os.path.exists(os.path.join(td, "prune.o")) else b""
        cls, mach = elf_machine(data)
        fails += not check(p.returncode == 0 and cls == 1 and mach == 3,
                           "Windows cfabric.exe prunes unused static inline asm", p)

        # Preprocess a standalone assembly file (used for kernel .S inputs).
        open(os.path.join(td, "pre.S"), "w").write(
            "#define VAL 7\n.globl pre_func\npre_func:\n\t.long VAL\n")
        p = run(tool_cmd(cfabric, "--target=x86_64-linux", "--grow-buffers",
                         "-E", "-P", "-o", "pre.i", "pre.S"), cwd=td)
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
        cmd = tool_cmd(cfabric, *flags, "--link", "-o", rel_self, *sources)
        p = run(cmd, cwd=ROOT, timeout=600)
        if p.returncode != 0:
            fails += not check(False, "Windows cfabric.exe self-host relink", p)
        else:
            prepare_exe(self_exe)
            p = run(tool_cmd(self_exe, "--version"), cwd=td)
            fails += not check(p.returncode == 0 and "cfabric" in p.stdout,
                               "self-hosted cfabric.exe --version", p)
            hello2_exe = os.path.join(td, "hello2.exe")
            p = run(tool_cmd(self_exe, "--target=x86_64-windows", "--grow-buffers",
                             "--exe", "-o", "hello2.exe", "hello.c"), cwd=td)
            fails += not check(p.returncode == 0, "self-hosted compiler links hello2.exe", p)
            prepare_exe(hello2_exe)
            p = run(tool_cmd(hello2_exe), cwd=td)
            fails += not check(p.returncode == 0 and "hello from cfabric.exe" in p.stdout,
                               "PE built by self-hosted compiler runs", p)

        # cfpkg: version + a pure kernel tool.
        p = run(tool_cmd(cfpkg, "--version"), cwd=td)
        fails += not check(p.returncode == 0 and "cfpkg" in p.stdout,
                           "cfpkg.exe --version", p)
        blob = bytes(range(256)) * 17
        open(os.path.join(td, "input.bin"), "wb").write(blob)
        p = run(tool_cmd(cfpkg, "kernel", "tool", "gzip", "input.bin", "input.bin.gz"), cwd=td)
        gz = os.path.join(td, "input.bin.gz")
        ok = p.returncode == 0 and os.path.exists(gz)
        if ok:
            raw = open(gz, "rb").read()
            ok = raw[:2] == b"\x1f\x8b" and gzip.decompress(raw) == blob
        fails += not check(ok, "cfpkg.exe kernel tool gzip round-trips", p)

        kernel_src = (os.environ.get("CF_WIN_KERNEL_SRC") or
                      os.environ.get("CF_WINE_KERNEL_SRC"))
        if kernel_src:
            log_path = os.path.join(td, "kernel-build.log")
            with open(log_path, "w") as logf:
                kp = subprocess.run(tool_cmd(cfpkg, "kernel", "linux", "build",
                                             win_path(kernel_src)),
                                    cwd=ROOT, timeout=2400, env=runner_env(),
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
    print("test_windows_host: all checks passed (%s)" % RUNNER)
    return 0


if __name__ == "__main__":
    sys.exit(main())
