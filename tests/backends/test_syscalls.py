#!/usr/bin/env python3
"""Check --syscalls and --no-free on cross-compiled objects and native programs."""
import platform
import subprocess
import tempfile
from pathlib import Path

CF = Path(__file__).resolve().parents[2] / "cfabric"

# Load the target's write number and enter the kernel.
WRITE = {
    "x86_64-linux": bytes.fromhex("b8 01 00 00 00 0f 05"),
    "aarch64-linux": bytes.fromhex("08 08 80 d2 01 00 00 d4"),
    "riscv64-linux": bytes.fromhex("93 08 00 04 73 00 00 00"),
    "s390x-linux": bytes.fromhex("a7 19 00 04 0a 00"),
    "x86_64-macos": bytes.fromhex("b8 04 00 00 02 0f 05"),
    "aarch64-macos": bytes.fromhex("90 00 80 d2 01 10 00 d4"),
}

PROGRAM = r"""
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
int main(void) {
    char buf[4];
    if (getpid() <= 0 || getppid() < 0) return 1;
    if (close(-1) != -1 || write(-1, "x", 1) != -1 || read(-1, buf, 1) != -1) return 2;
    if (pread(0, buf, 3, 2) != 3 || buf[0] != 'c') return 3;
    int fd = dup(1);
    if (fd < 0 || write(fd, buf, 3) != 3 || close(fd)) return 4;
    if (pwrite(0, "X", 1, 1) != 1 || fsync(0) || ftruncate(0, 4)) return 5;
    if (lseek(0, 0, SEEK_END) != 4) return 6;
    _exit(42);
    return 7;
}
"""

OTHER = """
void other(void) {
    if (getuid() != geteuid() || getgid() != getegid()) _Exit(8);
    exit(9);
}
"""

FREE = """
#include <stdlib.h>
static int calls;
static void *allocate(void) { calls++; return malloc(32); }
int main(void) { free(allocate()); return calls != 1; }
"""

FALLBACK = """
extern int close(int) __attribute__((weak));
extern long write(long, const void *, unsigned long);
extern int getpid(void) __asm__("other_pid");
extern int getppid(void) __attribute__((noinline));
extern int fsync(int, ...);
extern int dup(int);
int (*saved)(int) = dup;
int f(void) { return write(1, "x", 1) + close(1) + getpid() + getppid() + saved(2) + fsync(1); }
"""


def main():
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "probe.c"
        out = Path(tmp) / "out"

        def build(target, code, *flags):
            src.write_text(code)
            subprocess.run([CF, "--target=" + target, *flags, "-o", out, src], check=True)
            return out.read_bytes()

        host_arch = "aarch64" if platform.machine() == "arm64" else platform.machine()
        host_os = "macos" if platform.system() == "Darwin" else platform.system().lower()
        for target, instruction in WRITE.items():
            arch, system = target.split("-")
            prefix = b"\0_" if system == "macos" else b"\0"
            normal = build(target, FREE, "-c")
            retained = build(target, FREE, "--syscalls", "--no-free", "-c")
            assert prefix + b"free\0" in normal and prefix + b"free\0" not in retained, target
            assert prefix + b"malloc\0" in retained, target
            before = build(target, PROGRAM + OTHER, "-c")
            after = build(target, PROGRAM + OTHER, "--syscalls", "-c")
            assert instruction in after and instruction not in before, target
            names = ("read write pread pwrite close dup fsync ftruncate lseek getpid getppid "
                     "getuid geteuid getgid getegid _exit _Exit")
            for name in names.split():
                symbol = prefix + name.encode() + b"\0"
                assert symbol in before and symbol not in after, (target, name)
            assert prefix + b"exit\0" in after, target

            if system == "macos":
                mach = "extern unsigned mach_task_self(void); unsigned f(void) { return mach_task_self(); }"
                assert b"\0_mach_task_self\0" in build(target, mach, "--syscalls", "-c")
                # BSD reports errors with carry. Check both backends even on Linux.
                error = "48 19 d2 48 09 d0" if arch == "x86_64" else "00 30 9f da"
                assert instruction + bytes.fromhex(error) in after, target

            # The static s390x linker can supply read/write helpers but has
            # no getpid or pread helper. These must be inlined in the source.
            mode = "--link" if arch == "s390x" else "--exe"
            image = build(target, PROGRAM, "--syscalls", mode)
            assert instruction in image and prefix + b"write\0" not in image, target
            if system == host_os and arch == host_arch:
                subprocess.run([CF, "--syscalls", "-c", "-o", src.with_suffix(".o"), src], check=True)
                assert instruction in src.with_suffix(".o").read_bytes()
                data = Path(tmp) / "input"
                data.write_bytes(b"abcdef")
                with data.open("r+b") as stream:
                    result = subprocess.run([out], stdin=stream, capture_output=True)
                assert (result.returncode, result.stdout) == (42, b"cde"), result
                assert data.read_bytes() == b"aXcd"

        for target in ("x86_64-freebsd", "aarch64-android", "aarch64-linux-android",
                       "x86_64-linux-gnux32", "i386-linux", "aarch64-ios", "aarch64-apple-ios"):
            normal = build(target, PROGRAM, "-c")
            assert build(target, PROGRAM, "-c", "--syscalls") == normal, target

        fallback = build("x86_64-linux", FALLBACK, "--syscalls", "-c")
        for name in (b"close", b"write", b"other_pid", b"getppid", b"dup", b"fsync"):
            assert b"\0" + name + b"\0" in fallback, name
        local = "int getpid(void) { return 73; } int f(void) { return getpid(); }"
        assert build("x86_64-linux", local, "-c") == build("x86_64-linux", local, "--syscalls", "-c")

        # Indirect calls, custom implementations and argument side effects survive.
        indirect = "#include <stdlib.h>\nvoid (*release)(void *) = free;"
        assert b"\0free\0" in build("x86_64-linux", indirect, "--no-free", "-c")
        for program in (FREE, "int calls; void free(void *p) { calls++; } "
                              "int main(void) { free(0); return calls != 1; }"):
            src.write_text(program)
            subprocess.run([CF, "--nofree", "--exe", "-o", out, src], check=True)
            subprocess.run([out], check=True)
    print("[PASS] experimental Linux and macOS syscall inlining")
    print("[PASS] direct free call elision")


if __name__ == "__main__":
    main()
