#!/usr/bin/env python3
"""Opt-in Linux ELF runtime smoke test (Alpine netboot under QEMU system).

Run with `CF_ELF_VM=1 python3 tests/linker/test_elf_runtime.py` or
`make test-elf-vm`.  Downloads the Alpine v3.22 virt kernel and minirootfs
once into build/elfvm/ (cached), builds initramfs images containing CFabric-
built ELF binaries (including relocatable-object round trips and shared
libraries), boots them under qemu-system-{aarch64,x86_64,arm,riscv64}, and
checks stdout and exit status.  Downloaded kernels and rootfs archives live in
build/elfvm/ (see docs/elf-vm.md).  Skips cleanly when QEMU, cpio, network or
disk cache is unavailable.
"""
import gzip
import os
import shutil
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")
BASE = "https://dl-cdn.alpinelinux.org/alpine/v3.22/releases"
RISCV64_KERNEL_URL = ("https://deb.debian.org/debian/dists/trixie/main/installer-riscv64/"
                      "current/images/netboot/debian-installer/riscv64/linux")
CACHE = os.path.join(ROOT, "build", "elfvm")

TEST_C = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int g = 5;
int add(int a, int b) { return a + b + g; }
int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
int main(int argc, char **argv) {
    int v[3] = {3, 1, 2};
    qsort(v, 3, sizeof(int), cmp);
    char *p = malloc(32);
    strcpy(p, "vmlinux");
    printf("hello %s %d %d %d\n", p, add(2, 3), argc, v[0] * 100 + v[2]);
    free(p);
    return 7;
}
'''

MULTI_A = r'''
int shared_g = 9;
int add_two(int x) { return x + 2 + shared_g; }
'''

MULTI_B = r'''
#include <stdio.h>
int add_two(int);
int main(void) { printf("multi %d\n", add_two(1)); return 0; }
'''

RELO_A = r'''
int g = 3;
int add(int a, int b) { return a + b + g; }
int mul(int a, int b) { return a * b; }
int (*ops[2])(int, int) = { add, mul };
const char *names[2] = { "add", "mul" };
struct pair { int (*fn)(int, int); const char *name; int bias; };
struct pair table[2] = { { add, "add", 1 }, { mul, "mul", 2 } };
int use_table(int i, int a, int b) { return table[i].fn(a, b) + table[i].bias; }
'''

RELO_B = r'''
#include <stdio.h>
extern int g;
extern int (*ops[2])(int, int);
extern const char *names[2];
int use_table(int, int, int);
int main(void) {
    int a = ops[0](2, 3);
    int b = ops[1](4, 5);
    int c = use_table(1, 3, 4);
    printf("relo %s %s %d %d %d %d\n", names[0], names[1], a, b, c, g);
    return a != 8 || b != 20 || c != 14 || g != 3;
}
'''

CLANG_RELO_B = r'''
extern int printf(const char *, ...);
extern int g;
extern int (*ops[2])(int, int);
extern const char *names[2];
int use_table(int, int, int);
int main(void) {
    int a = ops[0](2, 3);
    int b = ops[1](4, 5);
    int c = use_table(1, 3, 4);
    printf("relo %s %s %d %d %d %d\n", names[0], names[1], a, b, c, g);
    return a != 8 || b != 20 || c != 14 || g != 3;
}
'''

TLS_SINGLE_C = r'''
#include <pthread.h>
#include <stdio.h>
_Thread_local int slot = 6;
static _Thread_local int zero;
static __thread int extra = 40;
int step(void) { return ++slot + (zero++ ? 100 : 0); }
static int local_step(void) { static _Thread_local int local = 30; return ++local; }
static void *worker(void *arg) {
    long id = (long)arg;
    if (slot != 6 || zero != 0) return (void *)1;
    for (int i = 0; i < 1000; i++) { slot += (int)id; zero++; }
    return slot == 6 + 1000 * id && zero == 1000 ? 0 : (void *)1;
}
int main(void) {
    pthread_t th[4];
    int bad = 0;
    int first = step();
    int l1 = local_step();
    int l2 = local_step();
    int ex = ++extra;
    for (long i = 0; i < 4; i++) pthread_create(&th[i], 0, worker, (void *)(i + 1));
    for (int i = 0; i < 4; i++) { void *r; pthread_join(th[i], &r); if (r) bad++; }
    printf("tls single %d %d %d %d %d %d %d\n", first, zero, bad, slot, l1, l2, ex);
    return bad || first != 7 || zero != 1 || slot != 7 || l1 != 31 || l2 != 32 || ex != 41;
}
'''

TLS_MULTI_A = r'''
_Thread_local int shared_slot = 10;
static _Thread_local int shared_zero;
int bump(void) { return ++shared_slot; }
int bump_zero(void) { return ++shared_zero; }
'''

TLS_MULTI_B = r'''
#include <pthread.h>
#include <stdio.h>
extern _Thread_local int shared_slot;
int bump(void);
int bump_zero(void);
static void *worker(void *arg) {
    long id = (long)arg;
    if (shared_slot != 10 || bump_zero() != 1) return (void *)1;
    for (int i = 0; i < 1000; i++) { shared_slot += (int)id; }
    return shared_slot == 10 + 1000 * id ? 0 : (void *)1;
}
int main(void) {
    pthread_t th[4];
    int bad = 0;
    int a = bump();
    int z = bump_zero();
    printf("tls multi %d %d\n", a, z);
    for (long i = 0; i < 4; i++) pthread_create(&th[i], 0, worker, (void *)(i + 1));
    for (int i = 0; i < 4; i++) { void *r; pthread_join(th[i], &r); if (r) bad++; }
    int end_slot = shared_slot;
    int end_bump = bump();
    int end_zero = bump_zero();
    printf("tls multi end %d %d %d %d\n", bad, end_slot, end_bump, end_zero);
    return bad || a != 11 || z != 1 || end_slot != 11 || end_bump != 12 || end_zero != 2;
}
'''

TLS_LIB_A = r'''
_Thread_local int lib_slot = 11;
static _Thread_local int local_zero;
int bump(void) { return ++lib_slot; }
int *slot_addr(void) { return &lib_slot; }
int local_zero_inc(void) { return ++local_zero; }
extern _Thread_local int host_slot;
int bump_host(void) { return ++host_slot; }
'''

TLS_LIB_B = r'''
_Thread_local int second_slot = 20;
int second_bump(void) { return ++second_slot; }
int *second_addr(void) { return &second_slot; }
'''

TLS_CLIENT_A = r'''
#include <pthread.h>
#include <stdio.h>
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
_Thread_local int host_slot = 50;
static int (*g_bump)(void);
static int (*g_lz)(void);
static void *worker(void *unused) {
    (void)unused;
    return (g_bump() == 12 && g_lz() == 1) ? 0 : (void *)1;
}
int main(void) {
    void *h = dlopen("/sh_single.so", 2);
    if (!h) { printf("err %s\n", dlerror()); return 1; }
    int (*bump)(void) = (int (*)(void))dlsym(h, "bump");
    int *(*slot_addr)(void) = (int *(*)(void))dlsym(h, "slot_addr");
    int (*lz)(void) = (int (*)(void))dlsym(h, "local_zero_inc");
    int (*bh)(void) = (int (*)(void))dlsym(h, "bump_host");
    if (!bump || !slot_addr || !lz || !bh) return 2;
    g_bump = bump; g_lz = lz;
    int a = bump(), b = *slot_addr(), c = lz();
    host_slot += 3;
    int d = bh();
    printf("tls sh %d %d %d %d\n", a, b, c, d);
    pthread_t th; void *r = 0;
    if (pthread_create(&th, 0, worker, 0) || pthread_join(th, &r) || r) return 3;
    printf("tls sh after %d\n", bump());
    return a != 12 || b != 12 || c != 1 || d != 54;
}
'''

TLS_CLIENT_B = r'''
#include <pthread.h>
#include <stdio.h>
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
_Thread_local int host_slot = 50;
static int (*g_bump)(void);
static int (*g_lz)(void);
static int (*g_second)(void);
static void *worker(void *unused) {
    (void)unused;
    return (g_bump() == 12 && g_lz() == 1 && g_second() == 21) ? 0 : (void *)1;
}
int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/sh_multi.so";
    void *h = dlopen(path, 2);
    if (!h) { printf("err %s\n", dlerror()); return 1; }
    int (*bump)(void) = (int (*)(void))dlsym(h, "bump");
    int *(*slot_addr)(void) = (int *(*)(void))dlsym(h, "slot_addr");
    int (*lz)(void) = (int (*)(void))dlsym(h, "local_zero_inc");
    int (*bh)(void) = (int (*)(void))dlsym(h, "bump_host");
    int (*sb)(void) = (int (*)(void))dlsym(h, "second_bump");
    int *(*sa)(void) = (int *(*)(void))dlsym(h, "second_addr");
    if (!bump || !slot_addr || !lz || !bh || !sb || !sa) return 2;
    g_bump = bump; g_lz = lz; g_second = sb;
    int a = bump(), b = *slot_addr(), c = lz();
    host_slot += 3;
    int d = bh();
    int e = sb(), f = *sa();
    printf("tls sh %d %d %d %d %d %d\n", a, b, c, d, e, f);
    pthread_t th; void *r = 0;
    if (pthread_create(&th, 0, worker, 0) || pthread_join(th, &r) || r) return 3;
    int a2 = sb(); /* keep call order explicit for deterministic output */
    int a1 = bump();
    printf("tls sh after %d %d\n", a1, a2);
    return a != 12 || b != 12 || c != 1 || d != 54 || e != 21 || f != 21 ||
           a1 != 13 || a2 != 22;
}
'''


TLS_DESC_LIB = r'''
_Thread_local int ext_tls;
static _Thread_local int loc_tls = 3;
int bump(void) { return ++ext_tls + ++loc_tls; }
int get_ext(void) { return ext_tls; }
int get_loc(void) { return loc_tls; }
'''

TLS_DESC_EXE = r'''
extern int printf(const char *, ...);
_Thread_local int slot = 6;
static int ls(void) { static _Thread_local int local = 30; return ++local; }
int main(void) {
    int a = slot, b = ls(), c = ls();
    printf("desc exe %d %d %d\n", a, b, c);
    return 0;
}
'''

TLS_DESC_CLIENT = r'''
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern int printf(const char *, ...);
int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/libdesc.so";
    void *h = dlopen(path, 2);
    if (!h) return 1;
    int (*bump)(void) = (int (*)(void))dlsym(h, "bump");
    int (*ge)(void) = (int (*)(void))dlsym(h, "get_ext");
    int (*gl)(void) = (int (*)(void))dlsym(h, "get_loc");
    if (!bump || !ge || !gl) return 2;
    int a = bump(), x = ge(), y = gl(), z = bump();
    printf("desc sh %d %d %d %d\n", a, x, y, z);
    return 0;
}
'''


def elf_rela_types(data):
    """Return the set of relocation types from all SHT_RELA sections."""
    if len(data) < 64 or data[:5] != b"\x7fELF\x02":
        return set()
    shoff = int.from_bytes(data[40:48], "little")
    shentsize = int.from_bytes(data[58:60], "little")
    shnum = int.from_bytes(data[60:62], "little")
    types = set()
    for i in range(shnum):
        sh = shoff + i * shentsize
        if sh + 64 > len(data):
            break
        if int.from_bytes(data[sh + 4:sh + 8], "little") != 4:
            continue
        off = int.from_bytes(data[sh + 24:sh + 32], "little")
        size = int.from_bytes(data[sh + 32:sh + 40], "little")
        for pos in range(0, size - 23, 24):
            if off + pos + 24 > len(data):
                break
            info = int.from_bytes(data[off + pos + 8:off + pos + 16], "little")
            types.add(info & 0xffffffff)
    return types


def fetch(url, dest):
    if os.path.exists(dest) and os.path.getsize(dest) > 0:
        return
    tmp = dest + ".part"
    with urllib.request.urlopen(url, timeout=60) as r, open(tmp, "wb") as f:
        shutil.copyfileobj(r, f)
    os.replace(tmp, dest)


def prepare(arch):
    d = os.path.join(CACHE, arch)
    os.makedirs(d, exist_ok=True)
    kernel = os.path.join(d, "linux" if arch == "riscv64" else "vmlinuz-virt")
    rootfs = os.path.join(d, "rootfs")
    marker = os.path.join(rootfs, ".prepared")
    if not os.path.exists(marker):
        if arch == "riscv64":
            fetch(RISCV64_KERNEL_URL, kernel)
        elif arch in ("x86", "armv7"):
            fetch(f"{BASE}/{arch}/netboot/vmlinuz-lts", kernel)
        else:
            fetch(f"{BASE}/{arch}/netboot/vmlinuz-virt", kernel)
        tar = os.path.join(d, f"minirootfs-{arch}.tar.gz")
        fetch(f"{BASE}/{arch}/alpine-minirootfs-3.22.0-{arch}.tar.gz", tar)
        if os.path.exists(rootfs):
            shutil.rmtree(rootfs)
        os.makedirs(rootfs)
        subprocess.run(["tar", "-xzf", tar, "-C", rootfs], check=True)
        if arch == "aarch64":
            os.symlink("/lib/ld-musl-aarch64.so.1", os.path.join(rootfs, "lib/ld-linux-aarch64.so.1"))
            os.symlink("/lib/libc.musl-aarch64.so.1", os.path.join(rootfs, "lib/libc.so.6"))
        elif arch == "x86":
            os.symlink("/lib/ld-musl-i386.so.1", os.path.join(rootfs, "lib/ld-linux.so.2"))
            os.symlink("/lib/libc.musl-i386.so.1", os.path.join(rootfs, "lib/libc.so.6"))
        elif arch == "armv7":
            os.symlink("/lib/ld-musl-armhf.so.1", os.path.join(rootfs, "lib/ld-linux-armhf.so.3"))
            os.symlink("/lib/libc.musl-armhf.so.1", os.path.join(rootfs, "lib/libc.so.6"))
        elif arch == "riscv64":
            os.symlink("/lib/ld-musl-riscv64.so.1",
                       os.path.join(rootfs, "lib/ld-linux-riscv64-lp64d.so.1"))
            os.symlink("/lib/libc.musl-riscv64.so.1", os.path.join(rootfs, "lib/libc.so.6"))
        else:
            os.makedirs(os.path.join(rootfs, "lib64"), exist_ok=True)
            os.symlink("/lib/ld-musl-x86_64.so.1", os.path.join(rootfs, "lib64/ld-linux-x86-64.so.2"))
            os.symlink("/lib/libc.musl-x86_64.so.1", os.path.join(rootfs, "lib/libc.so.6"))
        open(marker, "w").close()
    return d, kernel, rootfs


def run_vm(arch, rootfs, kernel, expected, args="", cmdline=None):
    machine = {"armv7": "arm", "x86": "x86_64"}.get(arch, arch)
    qemu = shutil.which("qemu-system-" + machine)
    if not qemu or not shutil.which("cpio") or not shutil.which("gzip"):
        raise RuntimeError(f"cannot boot {arch}: qemu-system-{machine}, cpio and gzip are required")
    init = os.path.join(rootfs, "init")
    command = cmdline if cmdline is not None else f"/app {args}"
    with open(init, "w") as f:
        f.write("#!/bin/sh\nmount -t proc proc /proc\nmount -t sysfs sys /sys\n"
                f"echo BOOT\n{command}\necho EXIT=$?\npoweroff -f\n")
    os.chmod(init, 0o755)
    initrd = os.path.join(os.path.dirname(rootfs), "initramfs.cpio.gz")
    subprocess.run(f"find . -print | cpio -o -H newc 2>/dev/null | gzip > {initrd}",
                   shell=True, cwd=rootfs, check=True)
    if arch == "aarch64":
        cmd = [qemu, "-M", "virt", "-cpu", "max", "-m", "256", "-nographic", "-no-reboot",
               "-kernel", kernel, "-initrd", initrd, "-append", "console=ttyAMA0 rdinit=/init quiet"]
    elif arch == "armv7":
        cmd = [qemu, "-M", "virt", "-cpu", "cortex-a15", "-m", "256", "-nographic", "-no-reboot",
               "-kernel", kernel, "-initrd", initrd, "-append", "console=ttyAMA0 rdinit=/init quiet"]
    elif arch == "riscv64":
        cmd = [qemu, "-M", "virt", "-cpu", "rv64", "-m", "256", "-nographic", "-no-reboot",
               "-kernel", kernel, "-initrd", initrd, "-append", "console=ttyS0 rdinit=/init quiet"]
    else:
        cmd = [qemu, "-M", "pc", "-cpu", "max", "-m", "256", "-nographic", "-no-reboot",
               "-kernel", kernel, "-initrd", initrd, "-append", "console=ttyS0 rdinit=/init quiet"]
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=45)
    except subprocess.TimeoutExpired:
        raise AssertionError("QEMU timed out")
    out = (p.stdout + p.stderr).replace("\r", "")
    for want in expected:
        assert want in out, f"missing {want!r} in kernel output tail:\n{out[-1500:]}"
    return True


def boot(arch, rootfs, kernel, app_srcs, expected, args="one two"):
    app = os.path.join(rootfs, "app")
    env = dict(os.environ, PATH="/nonexistent")
    target = {
        "aarch64": "aarch64-linux",
        "x86_64": "x86_64-linux",
        "x86": "i386-linux",
        "armv7": "armv7-linux",
        "riscv64": "riscv64-linux",
    }[arch]
    if len(app_srcs) == 1:
        cmd = [CF, "--target=" + target, "--exe", "-o", app, app_srcs[0]]
    else:
        cmd = [CF, "--target=" + target, "--link", "-o", app, *app_srcs]
    r = subprocess.run(cmd, env=env, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return run_vm(arch, rootfs, kernel, expected, args)


SH_LIB_A = r'''
#include <stdio.h>
extern int host_hook(int);
int g = 4;
int add(int a, int b) { return a + b + g; }
int (*fp)(int, int) = add;
int apply(int a, int b) { return fp(a, b); }
int call_hook(int x) { return host_hook(x) + 1; }
'''

SH_LIB_B = r'''
int twice(int x) { return 2 * x; }
'''

SH_CLIENT = r'''
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
extern int printf(const char *, ...);
int host_hook(int x) { return x * 2; }
int main(void) {
    void *h = dlopen("/sh.so", 2);
    if (!h) { printf("err %s\n", dlerror()); return 1; }
    int (*add)(int, int) = (int (*)(int, int))dlsym(h, "add");
    int (*apply)(int, int) = (int (*)(int, int))dlsym(h, "apply");
    int (*twice)(int) = (int (*)(int))dlsym(h, "twice");
    int (*call_hook)(int) = (int (*)(int))dlsym(h, "call_hook");
    if (!add || !apply || !call_hook) return 2;
    int a = add(2, 3), b = apply(4, 5), d = call_hook(5);
    int c = twice ? twice(21) : 42;
    printf("sh %d %d %d %d\n", a, b, c, d);
    return a != 9 || b != 13 || c != 42 || d != 11;
}
'''


def main():
    if os.environ.get("CF_ELF_VM") != "1":
        print("[SKIP] set CF_ELF_VM=1 (or run `make test-elf-vm`) to boot ELF images")
        return 0
    if not os.path.exists(CF):
        print("[SKIP] cfabric not built")
        return 0
    if not all(shutil.which(t) for t in ("qemu-system-aarch64", "qemu-system-x86_64",
                                         "qemu-system-arm", "qemu-system-riscv64",
                                         "cpio", "gzip", "tar")):
        print("[SKIP] qemu-system-{aarch64,x86_64,arm,riscv64}, cpio, gzip and tar are required")
        return 0
    try:
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "hello.c")
            with open(src, "w") as f:
                f.write(TEST_C)
            for arch in ("aarch64", "x86_64"):
                _, kernel, rootfs = prepare(arch)
                boot(arch, rootfs, kernel, [src],
                     ("hello vmlinux 10 3 103", "EXIT=7"))
                print(f"  [PASS] {arch} ELF executable under QEMU Linux")
            a = os.path.join(td, "a.c")
            b = os.path.join(td, "b.c")
            with open(a, "w") as f:
                f.write(MULTI_A)
            with open(b, "w") as f:
                f.write(MULTI_B)
            _, kernel, rootfs = prepare("aarch64")
            boot("aarch64", rootfs, kernel, [a, b], ("multi 12", "EXIT=0"))
            print("  [PASS] aarch64 multi-TU ELF executable under QEMU Linux")

            # Shared library: single-TU -shared and multi-TU --link -shared.
            sha = os.path.join(td, "sha.c")
            shb = os.path.join(td, "shb.c")
            cli = os.path.join(td, "client.c")
            with open(sha, "w") as f:
                f.write(SH_LIB_A)
            with open(shb, "w") as f:
                f.write(SH_LIB_B)
            with open(cli, "w") as f:
                f.write(SH_CLIENT)
            env = dict(os.environ, PATH="/nonexistent")
            sodst = os.path.join(rootfs, "sh.so")
            for label, cmd in (
                ("shared library", [CF, "--target=aarch64-linux", "-shared",
                                    "-o", sodst, sha]),
                ("multi-TU shared library", [CF, "--target=aarch64-linux", "--link",
                                             "-shared", "-o", sodst, sha, shb]),
            ):
                r = subprocess.run(cmd, env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                r = subprocess.run([CF, "--target=aarch64-linux", "--exe", "-o",
                                    os.path.join(rootfs, "app"), cli],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                run_vm("aarch64", rootfs, kernel, ("sh 9 13 42 11", "EXIT=0"))
                print(f"  [PASS] aarch64 {label} under QEMU Linux")

            # x86-64 multi-TU executable and shared libraries.
            _, xkernel, xrootfs = prepare("x86_64")
            boot("x86_64", xrootfs, xkernel, [a, b], ("multi 12", "EXIT=0"))
            print("  [PASS] x86_64 multi-TU ELF executable under QEMU Linux")
            xsodst = os.path.join(xrootfs, "sh.so")
            for label, cmd in (
                ("single-TU shared library", [CF, "--target=x86_64-linux", "-shared",
                                              "-o", xsodst, sha]),
                ("multi-TU shared library", [CF, "--target=x86_64-linux", "--link",
                                             "-shared", "-o", xsodst, sha, shb]),
            ):
                r = subprocess.run(cmd, env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                r = subprocess.run([CF, "--target=x86_64-linux", "--exe", "-o",
                                    os.path.join(xrootfs, "app"), cli],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                run_vm("x86_64", xrootfs, xkernel, ("sh 9 13 42 11", "EXIT=0"))
                print(f"  [PASS] x86_64 {label} under QEMU Linux")

            # IA-32 ELF32 executable and multi-TU executable under QEMU Linux.
            _, ikernel, irootfs = prepare("x86")
            isrc = os.path.join(td, "i386.c")
            with open(isrc, "w") as f:
                f.write('#include <stdio.h>\nint main(void) { printf("i386 ok\\n"); return 0; }\n')
            ia = os.path.join(td, "ia.c"); ib = os.path.join(td, "ib.c")
            with open(ia, "w") as f:
                f.write("int g = 5;\nint add(int a, int b) { return a + b + g; }\n")
            with open(ib, "w") as f:
                f.write('#include <stdio.h>\nextern int g;\nint add(int, int);\n'
                        'int main(void) { printf("i386multi %d %d\\n", add(2, 3), g); return 0; }\n')
            for label, cmd, expected in (
                ("IA-32 ELF executable",
                 [CF, "--target=i386-linux", "--exe", "-o", os.path.join(irootfs, "app"), isrc],
                 ("i386 ok", "EXIT=0")),
                ("IA-32 multi-TU ELF executable",
                 [CF, "--target=i386-linux", "--link", "-o", os.path.join(irootfs, "app"), ia, ib],
                 ("i386multi 10 5", "EXIT=0")),
            ):
                r = subprocess.run(cmd, env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                run_vm("x86", irootfs, ikernel, expected)
                print(f"  [PASS] {label} under QEMU Linux")
            print("  [PASS] x86_64 shared library under QEMU Linux")

            # IA-32 shared libraries with dlopen/dlsym.
            iso = os.path.join(irootfs, "sh.so")
            for label, cmd in (
                ("single-TU shared library", [CF, "--target=i386-linux", "-shared",
                                              "-o", iso, sha]),
                ("multi-TU shared library", [CF, "--target=i386-linux", "--link",
                                             "-shared", "-o", iso, sha, shb]),
            ):
                r = subprocess.run(cmd, env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                r = subprocess.run([CF, "--target=i386-linux", "--exe", "-o",
                                    os.path.join(irootfs, "app"), cli],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                run_vm("x86", irootfs, ikernel, ("sh 9 13 42 11", "EXIT=0"))
                print(f"  [PASS] x86 IA-32 {label} under QEMU Linux")

            itls = os.path.join(td, "i386_tls.c")
            itls_lib = os.path.join(td, "i386_tls_lib.c")
            itls_cli = os.path.join(td, "i386_tls_cli.c")
            with open(itls, "w") as f:
                f.write(
                    "#include <pthread.h>\n#include <stdio.h>\n"
                    "__thread int t = 5;\n"
                    "static int bump(void) { static _Thread_local int l = 30; return ++l; }\n"
                    "static void *worker(void *a) { (void)a; if (t != 5) return (void *)1; "
                    "t = 9; return (void *)(long)t; }\n"
                    "int main(void) { pthread_t th; void *r; t = 7; int a = bump(), b = bump(); "
                    "if (pthread_create(&th, 0, worker, 0) || pthread_join(th, &r)) return 1; "
                    "printf(\"i386tls %d %ld %d %d\\n\", t, (long)r, a, b); "
                    "return t != 7 || (long)r != 9 || a != 31 || b != 32; }\n")
            r = subprocess.run([CF, "--target=i386-linux", "--exe", "-o",
                                os.path.join(irootfs, "app"), itls], env=env,
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            run_vm("x86", irootfs, ikernel, ("i386tls 7 9 31 32", "EXIT=0"))
            with open(itls_lib, "w") as f:
                f.write("__thread int lt = 6; static __thread int lz = 2; "
                        "int bump(void) { lt += 2; lz += 1; return lt + lz; }\n")
            with open(itls_cli, "w") as f:
                f.write("#include <stdio.h>\nextern void *dlopen(const char *, int);\n"
                        "extern void *dlsym(void *, const char *);\n"
                        "int main(void) { void *h = dlopen(\"/sh.so\", 2); if (!h) return 1; "
                        "int (*b)(void) = (int (*)(void))dlsym(h, \"bump\"); if (!b) return 2; "
                        "int x = b(); int y = b(); "
                        "printf(\"i386tls sh %d %d\\n\", x, y); return 0; }\n")
            r = subprocess.run([CF, "--target=i386-linux", "-shared", "-o",
                                os.path.join(irootfs, "sh.so"), itls_lib], env=env,
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            r = subprocess.run([CF, "--target=i386-linux", "--exe", "-o",
                                os.path.join(irootfs, "app"), itls_cli], env=env,
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            run_vm("x86", irootfs, ikernel, ("i386tls sh 11 14", "EXIT=0"))
            run_vm("x86", irootfs, ikernel, ("i386tls sh 11 14", "EXIT=0"),
                   cmdline="LD_PRELOAD=/sh.so /app")
            print("  [PASS] IA-32 hosted TLS (pthread isolation, dlopen and LD_PRELOAD)")

            # ARM32 (armv7) hosted ELF32 executables, multi-TU, and shared libs.
            _, akernel, arootfs = prepare("armv7")
            arm_src = os.path.join(td, "arm.c")
            with open(arm_src, "w") as f:
                f.write('#include <stdio.h>\nint main(void) { printf("armv7 ok\\n"); return 0; }\n')
            for label, cmd, expected in (
                ("ARM32 ELF executable",
                 [CF, "--target=armv7-linux", "--exe", "-o", os.path.join(arootfs, "app"), arm_src],
                 ("armv7 ok", "EXIT=0")),
                ("ARM32 multi-TU ELF executable",
                 [CF, "--target=armv7-linux", "--link", "-o", os.path.join(arootfs, "app"), a, b],
                 ("multi 12", "EXIT=0")),
            ):
                r = subprocess.run(cmd, env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                run_vm("armv7", arootfs, akernel, expected)
                print(f"  [PASS] {label} under QEMU Linux")
            aso = os.path.join(arootfs, "sh.so")
            for label, cmd in (
                ("single-TU shared library", [CF, "--target=armv7-linux", "-shared",
                                              "-o", aso, sha]),
                ("multi-TU shared library", [CF, "--target=armv7-linux", "--link",
                                             "-shared", "-o", aso, sha, shb]),
            ):
                r = subprocess.run(cmd, env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                r = subprocess.run([CF, "--target=armv7-linux", "--exe", "-o",
                                    os.path.join(arootfs, "app"), cli],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                run_vm("armv7", arootfs, akernel, ("sh 9 13 42 11", "EXIT=0"))
                print(f"  [PASS] ARM32 {label} under QEMU Linux")

            # ARM32 hosted TLS: pthread isolation, shared-library dlopen TLS.
            atls = os.path.join(td, "arm_tls.c")
            atls_lib = os.path.join(td, "arm_tls_lib.c")
            atls_cli = os.path.join(td, "arm_tls_cli.c")
            with open(atls, "w") as f:
                f.write(
                    "#include <pthread.h>\n#include <stdio.h>\n"
                    "__thread int t = 5;\n"
                    "static int bump(void) { static _Thread_local int l = 30; return ++l; }\n"
                    "static void *worker(void *a) { (void)a; if (t != 5) return (void *)1; "
                    "t = 9; return (void *)(long)t; }\n"
                    "int main(void) { pthread_t th; void *r; t = 7; int a = bump(), b = bump(); "
                    "if (pthread_create(&th, 0, worker, 0) || pthread_join(th, &r)) return 1; "
                    "printf(\"armtls %d %ld %d %d\\n\", t, (long)r, a, b); "
                    "return t != 7 || (long)r != 9 || a != 31 || b != 32; }\n")
            r = subprocess.run([CF, "--target=armv7-linux", "--exe", "-o",
                                os.path.join(arootfs, "app"), atls], env=env,
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            run_vm("armv7", arootfs, akernel, ("armtls 7 9 31 32", "EXIT=0"))
            with open(atls_lib, "w") as f:
                f.write("__thread int lt = 6; static __thread int lz = 2; "
                        "int bump(void) { lt += 2; lz += 1; return lt + lz; }\n")
            with open(atls_cli, "w") as f:
                f.write("#include <stdio.h>\nextern void *dlopen(const char *, int);\n"
                        "extern void *dlsym(void *, const char *);\n"
                        "int main(void) { void *h = dlopen(\"/sh.so\", 2); if (!h) return 1; "
                        "int (*b)(void) = (int (*)(void))dlsym(h, \"bump\"); if (!b) return 2; "
                        "int x = b(); int y = b(); "
                        "printf(\"armtls sh %d %d\\n\", x, y); return 0; }\n")
            r = subprocess.run([CF, "--target=armv7-linux", "-shared", "-o",
                                os.path.join(arootfs, "sh.so"), atls_lib], env=env,
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            r = subprocess.run([CF, "--target=armv7-linux", "--exe", "-o",
                                os.path.join(arootfs, "app"), atls_cli], env=env,
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            run_vm("armv7", arootfs, akernel, ("armtls sh 11 14", "EXIT=0"))
            run_vm("armv7", arootfs, akernel, ("armtls sh 11 14", "EXIT=0"),
                   cmdline="LD_PRELOAD=/sh.so /app")
            print("  [PASS] ARM32 hosted TLS (pthread isolation, dlopen and LD_PRELOAD)")

            # RV64 hosted ELF64 executable, multi-TU, and shared libraries.
            _, rkernel, rrootfs = prepare("riscv64")
            for label, cmd, expected in (
                ("RV64 ELF executable",
                 [CF, "--target=riscv64-linux", "--exe", "-o",
                  os.path.join(rrootfs, "app"), src],
                 ("hello vmlinux 10 3 103", "EXIT=7")),
                ("RV64 multi-TU ELF executable",
                 [CF, "--target=riscv64-linux", "--link", "-o",
                  os.path.join(rrootfs, "app"), a, b],
                 ("multi 12", "EXIT=0")),
            ):
                r = subprocess.run(cmd, env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                run_vm("riscv64", rrootfs, rkernel, expected, "one two")
                print(f"  [PASS] {label} under QEMU Linux")
            rso = os.path.join(rrootfs, "sh.so")
            for label, cmd in (
                ("single-TU shared library", [CF, "--target=riscv64-linux", "-shared",
                                              "-o", rso, sha]),
                ("multi-TU shared library", [CF, "--target=riscv64-linux", "--link",
                                             "-shared", "-o", rso, sha, shb]),
            ):
                r = subprocess.run(cmd, env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                r = subprocess.run([CF, "--target=riscv64-linux", "--exe", "-o",
                                    os.path.join(rrootfs, "app"), cli],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                run_vm("riscv64", rrootfs, rkernel, ("sh 9 13 42 11", "EXIT=0"), "one two")
                print(f"  [PASS] RV64 {label} under QEMU Linux")

            # Native relocatable-object round trips: -c each TU then --link
            # (all .o inputs and a mixed .o + .c link), plus a shared library
            # linked from a CFabric object.
            ra = os.path.join(td, "ra.c")
            rb = os.path.join(td, "rb.c")
            with open(ra, "w") as f:
                f.write(RELO_A)
            with open(rb, "w") as f:
                f.write(RELO_B)
            for arch, target in (("aarch64", "aarch64-linux"),
                                 ("x86_64", "x86_64-linux"),
                                 ("riscv64", "riscv64-linux")):
                _, objkernel, objrootfs = prepare(arch)
                oa = os.path.join(td, arch + "_ra.o")
                ob = os.path.join(td, arch + "_rb.o")
                for src, obj in ((ra, oa), (rb, ob)):
                    r = subprocess.run([CF, "--target=" + target, "-c", "-o", obj, src],
                                       env=env, capture_output=True, text=True)
                    assert r.returncode == 0, (arch, "object", src, r.stderr)
                for label, inputs in (
                    ("object round trip", [oa, ob]),
                    ("mixed object/source link", [oa, rb]),
                ):
                    r = subprocess.run([CF, "--target=" + target, "--link", "-o",
                                        os.path.join(objrootfs, "app"), *inputs],
                                       env=env, capture_output=True, text=True)
                    assert r.returncode == 0, (arch, label, r.stderr)
                    run_vm(arch, objrootfs, objkernel,
                           ("relo add mul 8 20 14", "EXIT=0"))
                    print(f"  [PASS] {arch} {label} under QEMU Linux")
                lobj = os.path.join(td, arch + "_lib.o")
                r = subprocess.run([CF, "--target=" + target, "-c", "-o", lobj, sha],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, (arch, "shared object", r.stderr)
                r = subprocess.run([CF, "--target=" + target, "--link", "-shared", "-o",
                                    os.path.join(objrootfs, "sh.so"), lobj],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, (arch, "object shared link", r.stderr)
                r = subprocess.run([CF, "--target=" + target, "--exe", "-o",
                                    os.path.join(objrootfs, "app"), cli],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, r.stderr
                run_vm(arch, objrootfs, objkernel, ("sh 9 13 42 11", "EXIT=0"))
                print(f"  [PASS] {arch} object-linked shared library under QEMU Linux")

            # Archives of CFabric objects and (when a cross-capable clang and
            # llvm-ar are available) compiler-generated ELF objects.
            ar = shutil.which("llvm-ar")
            for cand in ("/opt/homebrew/opt/llvm/bin/llvm-ar",
                         "/usr/local/opt/llvm/bin/llvm-ar"):
                if not ar and os.path.exists(cand):
                    ar = cand
            if not ar:
                ar = shutil.which("ar")
            if ar:
                for arch, target in (("aarch64", "aarch64-linux"),
                                     ("x86_64", "x86_64-linux"),
                                     ("riscv64", "riscv64-linux")):
                    _, akernel, arootfs = prepare(arch)
                    oa = os.path.join(td, arch + "_arc_a.o")
                    ob = os.path.join(td, arch + "_arc_b.o")
                    for src, obj in ((ra, oa), (rb, ob)):
                        r = subprocess.run([CF, "--target=" + target, "-c", "-o", obj, src],
                                           env=env, capture_output=True, text=True)
                        assert r.returncode == 0, (arch, "archive object", r.stderr)
                    liba = os.path.join(td, arch + "_liba.a")
                    r = subprocess.run([ar, "rcs", liba, oa], capture_output=True, text=True)
                    if r.returncode != 0:
                        print(f"  [SKIP] {arch} archive test (ar unavailable/failed)")
                        continue
                    r = subprocess.run([CF, "--target=" + target, "--link", "-o",
                                        os.path.join(arootfs, "app"), liba, ob],
                                       env=env, capture_output=True, text=True)
                    assert r.returncode == 0, (arch, "archive link", r.stderr)
                    run_vm(arch, arootfs, akernel, ("relo add mul 8 20 14", "EXIT=0"))
                    print(f"  [PASS] {arch} CFabric object archive under QEMU Linux")

            clang = shutil.which("clang")
            if not clang:
                for cand in ("/opt/homebrew/opt/llvm/bin/clang",
                             "/usr/local/opt/llvm/bin/clang"):
                    if os.path.exists(cand):
                        clang = cand
                        break
            if clang and ar:
                ca = os.path.join(td, "clang_a.c")
                cb = os.path.join(td, "clang_b.c")
                with open(ca, "w") as f:
                    f.write(RELO_A)
                with open(cb, "w") as f:
                    f.write(CLANG_RELO_B)
                for arch, target, triple in (
                    ("aarch64", "aarch64-linux", "aarch64-linux-gnu"),
                    ("x86_64", "x86_64-linux", "x86_64-linux-gnu"),
                    ("riscv64", "riscv64-linux", "riscv64-linux-gnu"),
                ):
                    _, ckernel, crootfs = prepare(arch)
                    for opt in (["-fPIC"], []):
                        c_oa = os.path.join(td, f"{arch}_clang_a.o")
                        c_ob = os.path.join(td, f"{arch}_clang_b.o")
                        built = True
                        for src, obj in ((ca, c_oa), (cb, c_ob)):
                            r = subprocess.run([clang, "--target=" + triple, *opt,
                                                "-O1", "-c", "-o", obj, src],
                                               capture_output=True, text=True)
                            if r.returncode != 0:
                                built = False
                                break
                        if not built:
                            print(f"  [SKIP] {arch} clang object test (cross target unavailable)")
                            break
                        label = "fPIC" if opt else "non-PIC"
                        r = subprocess.run([CF, "--target=" + target, "--link", "-o",
                                            os.path.join(crootfs, "app"), c_oa, c_ob],
                                           env=env, capture_output=True, text=True)
                        assert r.returncode == 0, (arch, label, "clang object link", r.stderr)
                        run_vm(arch, crootfs, ckernel, ("relo add mul 8 20 14", "EXIT=0"))
                        print(f"  [PASS] {arch} clang {label} objects under QEMU Linux")
                        clib = os.path.join(td, f"{arch}_clang.a")
                        r = subprocess.run([ar, "rcs", clib, c_oa],
                                           capture_output=True, text=True)
                        if r.returncode == 0:
                            r = subprocess.run([CF, "--target=" + target, "--link", "-o",
                                                os.path.join(crootfs, "app"), clib, c_ob],
                                               env=env, capture_output=True, text=True)
                            assert r.returncode == 0, (arch, label, "clang archive link", r.stderr)
                            run_vm(arch, crootfs, ckernel, ("relo add mul 8 20 14", "EXIT=0"))
                            print(f"  [PASS] {arch} clang {label} archive under QEMU Linux")
            # Self-contained TLS: PT_TLS/.tdata/.tbss, initial-exec TLS GOT
            # slots and dynamic TPOFF/TPREL relocations on all three targets.
            tls_files = {
                "single.c": TLS_SINGLE_C,
                "multi_a.c": TLS_MULTI_A,
                "multi_b.c": TLS_MULTI_B,
                "lib_a.c": TLS_LIB_A,
                "lib_b.c": TLS_LIB_B,
                "cli_a.c": TLS_CLIENT_A,
                "cli_b.c": TLS_CLIENT_B,
            }
            for fname, text in tls_files.items():
                with open(os.path.join(td, fname), "w") as f:
                    f.write(text)
            for arch, target in (("aarch64", "aarch64-linux"),
                                 ("x86_64", "x86_64-linux"),
                                 ("riscv64", "riscv64-linux")):
                _, tkernel, trootfs = prepare(arch)
                def build_tls(args, out):
                    r = subprocess.run([CF, "--target=" + target, *args, "-o", out],
                                       env=env, capture_output=True, text=True)
                    assert r.returncode == 0, (arch, args, r.stderr)
                    os.chmod(out, 0o755)
                    return out
                single = build_tls(["--exe", os.path.join(td, "single.c")],
                                   os.path.join(trootfs, "app_tls_single"))
                pic_single = build_tls(["--exe", "-fPIC", os.path.join(td, "single.c")],
                                       os.path.join(trootfs, "app_tls_pic_single"))
                multi = build_tls(["--link", os.path.join(td, "multi_a.c"),
                                   os.path.join(td, "multi_b.c")],
                                  os.path.join(trootfs, "app_tls_multi"))
                ta = os.path.join(td, f"{arch}_tls_a.o")
                tb = os.path.join(td, f"{arch}_tls_b.o")
                ta_pic = os.path.join(td, f"{arch}_tls_a_pic.o")
                tb_pic = os.path.join(td, f"{arch}_tls_b_pic.o")
                for src, obj, pic_obj in (("multi_a.c", ta, ta_pic),
                                          ("multi_b.c", tb, tb_pic)):
                    for flags, out_obj in (([], obj), (["-fPIC"], pic_obj)):
                        r = subprocess.run([CF, "--target=" + target, *flags, "-c",
                                            "-o", out_obj, os.path.join(td, src)],
                                           env=env, capture_output=True, text=True)
                        assert r.returncode == 0, (arch, "TLS object", src, r.stderr)
                multi_obj = build_tls(["--link", ta, tb],
                                      os.path.join(trootfs, "app_tls_obj"))
                multi_pic_obj = build_tls(["--link", ta_pic, tb_pic],
                                          os.path.join(trootfs, "app_tls_pic_obj"))
                tla = os.path.join(td, f"{arch}_tls_la.o")
                tlb = os.path.join(td, f"{arch}_tls_lb.o")
                tla_pic = os.path.join(td, f"{arch}_tls_la_pic.o")
                tlb_pic = os.path.join(td, f"{arch}_tls_lb_pic.o")
                for src, obj, pic_obj in (("lib_a.c", tla, tla_pic),
                                          ("lib_b.c", tlb, tlb_pic)):
                    for flags, out_obj in (([], obj), (["-fPIC"], pic_obj)):
                        r = subprocess.run([CF, "--target=" + target, *flags, "-c",
                                            "-o", out_obj, os.path.join(td, src)],
                                           env=env, capture_output=True, text=True)
                        assert r.returncode == 0, (arch, "TLS lib object", src, r.stderr)
                sh_single = build_tls(["-shared", os.path.join(td, "lib_a.c")],
                                      os.path.join(trootfs, "sh_single.so"))
                sh_multi = build_tls(["--link", "-shared", os.path.join(td, "lib_a.c"),
                                      os.path.join(td, "lib_b.c")],
                                     os.path.join(trootfs, "sh_multi.so"))
                sh_obj = build_tls(["--link", "-shared", tla, tlb],
                                   os.path.join(trootfs, "sh_obj.so"))
                sh_obj_pic = build_tls(["--link", "-shared", tla_pic, tlb_pic],
                                       os.path.join(trootfs, "sh_obj_pic.so"))
                cli_a = build_tls(["--exe", os.path.join(td, "cli_a.c")],
                                  os.path.join(trootfs, "app_tls_cli_a"))
                cli_b = build_tls(["--exe", os.path.join(td, "cli_b.c")],
                                  os.path.join(trootfs, "app_tls_cli_b"))
                cmd1 = "\n".join([
                    "/app_tls_single; echo TLS_SINGLE=$?",
                    "/app_tls_pic_single; echo TLS_PIC_SINGLE=$?",
                    "/app_tls_multi; echo TLS_MULTI=$?",
                    "/app_tls_obj; echo TLS_OBJ=$?",
                    "/app_tls_pic_obj; echo TLS_PIC_OBJ=$?",
                ])
                run_vm(arch, trootfs, tkernel,
                       ("tls single 7 1 0 7 31 32 41", "TLS_SINGLE=0",
                        "tls single 7 1 0 7 31 32 41", "TLS_PIC_SINGLE=0",
                        "tls multi 11 1", "tls multi end 0 11 12 2", "TLS_MULTI=0",
                        "tls multi end 0 11 12 2", "TLS_OBJ=0",
                        "tls multi end 0 11 12 2", "TLS_PIC_OBJ=0", "EXIT=0"),
                       cmdline=cmd1)
                sh_cmd = ("/app_tls_cli_a; echo TLS_DL_SINGLE=$?\n"
                          "/app_tls_cli_b /sh_multi.so; echo TLS_DL_MULTI=$?\n"
                          "/app_tls_cli_b /sh_obj_pic.so; echo TLS_DL_OBJ=$?\n"
                          "env LD_PRELOAD=/sh_single.so /app_tls_cli_a; echo TLS_SH_SINGLE=$?\n"
                          "env LD_PRELOAD=/sh_multi.so /app_tls_cli_b /sh_multi.so; echo TLS_SH_MULTI=$?\n"
                          "env LD_PRELOAD=/sh_obj.so /app_tls_cli_b /sh_obj.so; echo TLS_SH_OBJ=$?")
                run_vm(arch, trootfs, tkernel,
                       ("tls sh 12 12 1 54", "tls sh after 13", "TLS_DL_SINGLE=0",
                        "tls sh 12 12 1 54 21 21", "tls sh after 13 22", "TLS_DL_MULTI=0",
                        "tls sh 12 12 1 54 21 21", "tls sh after 13 22", "TLS_DL_OBJ=0",
                        "tls sh 12 12 1 54", "tls sh after 13", "TLS_SH_SINGLE=0",
                        "tls sh 12 12 1 54 21 21", "tls sh after 13 22", "TLS_SH_MULTI=0",
                        "tls sh 12 12 1 54 21 21", "tls sh after 13 22", "TLS_SH_OBJ=0",
                        "EXIT=0"), cmdline=sh_cmd)
                print(f"  [PASS] {arch} TLS executables, multi-TU/object links, dlopen and shared libraries under QEMU Linux")

            # Compiler-generated TLSDESC objects (Clang x86-64 gnu2, Clang
            # AArch64 default, GCC/Clang RISC-V desc) linked into shared
            # libraries and executables.
            td_lib = os.path.join(td, "desc_lib.c")
            td_exe = os.path.join(td, "desc_exe.c")
            td_cli = os.path.join(td, "desc_cli.c")
            with open(td_lib, "w") as f:
                f.write(TLS_DESC_LIB)
            with open(td_exe, "w") as f:
                f.write(TLS_DESC_EXE)
            with open(td_cli, "w") as f:
                f.write(TLS_DESC_CLIENT)
            desc_expected = {
                "x86_64": {34}, "aarch64": {562}, "riscv64": {62},
            }
            for arch, target, triple in (
                ("aarch64", "aarch64-linux", "aarch64-linux-gnu"),
                ("x86_64", "x86_64-linux", "x86_64-linux-gnu"),
                ("riscv64", "riscv64-linux", "riscv64-linux-gnu"),
            ):
                candidates = []
                if clang:
                    flags = ["-fPIC", "-O1"]
                    if arch == "x86_64":
                        flags.append("-mtls-dialect=gnu2")
                    elif arch == "riscv64":
                        flags.append("-mtls-dialect=desc")
                    candidates.append([clang, "--target=" + triple] + flags)
                if arch == "riscv64":
                    for ccname in ("riscv64-linux-gnu-gcc", "riscv64-elf-gcc"):
                        cc = shutil.which(ccname)
                        if cc:
                            candidates.append([cc, "-fPIC", "-O1", "-mtls-dialect=desc"])
                chosen = None
                lib_obj = os.path.join(td, f"{arch}_desc_lib.o")
                exe_obj = os.path.join(td, f"{arch}_desc_exe.o")
                for compiler in candidates:
                    r = subprocess.run(compiler + ["-c", td_lib, "-o", lib_obj],
                                       capture_output=True, text=True)
                    if r.returncode != 0:
                        continue
                    r = subprocess.run(compiler + ["-c", td_exe, "-o", exe_obj],
                                       capture_output=True, text=True)
                    if r.returncode != 0:
                        continue
                    types = elf_rela_types(open(lib_obj, "rb").read())
                    if desc_expected[arch] <= types:
                        chosen = compiler
                        break
                if chosen is None:
                    print(f"  [SKIP] {arch} TLSDESC compiler objects unavailable")
                    continue
                _, dkernel, drootfs = prepare(arch)
                sh_so = os.path.join(td, f"{arch}_desc.so")
                r = subprocess.run([CF, "--target=" + target, "--link", "-shared",
                                    "-o", sh_so, lib_obj],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, (arch, "TLSDESC shared link", r.stderr)
                shutil.copy2(sh_so, os.path.join(drootfs, "libdesc.so"))
                r = subprocess.run([CF, "--target=" + target, "--link", "-o",
                                    os.path.join(drootfs, "app_desc_exe"), exe_obj],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, (arch, "TLSDESC executable link", r.stderr)
                r = subprocess.run([CF, "--target=" + target, "--exe", "-o",
                                    os.path.join(drootfs, "app_desc_sh"), td_cli],
                                   env=env, capture_output=True, text=True)
                assert r.returncode == 0, (arch, "TLSDESC client", r.stderr)
                os.chmod(os.path.join(drootfs, "app_desc_exe"), 0o755)
                os.chmod(os.path.join(drootfs, "app_desc_sh"), 0o755)
                cmd = ("/app_desc_sh /libdesc.so; echo DESC_SH=$?\n"
                       "/app_desc_exe; echo DESC_EXE=$?")
                run_vm(arch, drootfs, dkernel,
                       ("desc sh 5 1 4 7", "DESC_SH=0",
                        "desc exe 6 31 32", "DESC_EXE=0", "EXIT=0"),
                       cmdline=cmd)
                print(f"  [PASS] {arch} compiler TLSDESC objects (dlopen + executable) under QEMU Linux")

            # CFabric -mtls-dialect=desc codegen: direct executable, shared
            # library, and relocatable-object link paths.
            for arch, target in (("aarch64", "aarch64-linux"),
                                 ("x86_64", "x86_64-linux"),
                                 ("riscv64", "riscv64-linux")):
                _, cdkernel, cdrootfs = prepare(arch)
                cso = os.path.join(td, f"{arch}_cf_tlsdesc.so")
                for label, args, out in (
                    ("shared", ["-shared", "-mtls-dialect=desc", "-o", cso], None),
                    ("exe", ["--exe", "-mtls-dialect=desc", "-o",
                             os.path.join(cdrootfs, "app_cf_exe"), td_exe], None),
                    ("client", ["--exe", "-o",
                                os.path.join(cdrootfs, "app_cf_sh"), td_cli], None),
                ):
                    r = subprocess.run([CF, "--target=" + target] + args +
                                       ([td_lib] if label == "shared" else []),
                                       env=env, capture_output=True, text=True)
                    assert r.returncode == 0, (arch, "CF TLSdesc " + label, r.stderr)
                shutil.copy2(cso, os.path.join(cdrootfs, "libdesc.so"))
                os.chmod(os.path.join(cdrootfs, "app_cf_exe"), 0o755)
                os.chmod(os.path.join(cdrootfs, "app_cf_sh"), 0o755)
                cmd = ("/app_cf_sh /libdesc.so; echo CF_DESC_SH=$?\n"
                       "/app_cf_exe; echo CF_DESC_EXE=$?")
                run_vm(arch, cdrootfs, cdkernel,
                       ("desc sh 5 1 4 7", "CF_DESC_SH=0",
                        "desc exe 6 31 32", "CF_DESC_EXE=0", "EXIT=0"),
                       cmdline=cmd)
                print(f"  [PASS] {arch} CFabric -mtls-dialect=desc codegen (dlopen + executable)")
    except Exception as e:
        if isinstance(e, (urllib.error.URLError, TimeoutError, ConnectionError)):
            print("[SKIP] network unavailable:", e)
            return 0
        print("[FAIL]", e)
        return 1
    print("ELF runtime smoke tests passed under QEMU")
    return 0


if __name__ == "__main__":
    sys.exit(main())
