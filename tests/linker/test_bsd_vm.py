#!/usr/bin/env python3
"""Opt-in BSD ELF runtime smoke test (BSD images under QEMU system).

Run with `CF_BSD_VM=1 python3 tests/linker/test_bsd_vm.py` (or
`make test-bsd-vm`).  Downloads/uses cached FreeBSD, NetBSD, OpenBSD and
DragonFly VM media under build/bsdvm/, injects CFabric-built ELF executables,
relocatable-object round trips, `-g`/`--gc-functions` builds and shared
libraries through a seed ISO (or OpenBSD's ramdisk installer shell), boots
each OS under QEMU, runs the binaries, and checks stdout and exit status.  The
shared-library client also checks symbol interposition from the executable.

x86-64 images: FreeBSD, NetBSD, OpenBSD, DragonFly.
AArch64 images: FreeBSD, NetBSD, OpenBSD (DragonFly is x86-64 only).
Set CF_BSD_ARCHES=x86_64 or CF_BSD_ARCHES=aarch64 to run one architecture.
AArch64 tests need qemu-system-aarch64 and EDK2 AArch64 firmware (override
with CF_AARCH64_BIOS=/path/to/firmware.fd).  Set CF_BSD_KEEP_IMAGES=1 to
keep decompressed working images; otherwise they are removed after each OS
test so only the downloaded archives remain cached.  Skips cleanly when QEMU,
ISO tooling, firmware, network or the disk cache are unavailable.
"""
import gzip
import lzma
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")
CACHE = os.path.join(ROOT, "build", "bsdvm")

FREEBSD_URL = ("https://download.freebsd.org/releases/VM-IMAGES/14.5-RELEASE/amd64/Latest/"
               "FreeBSD-14.5-RELEASE-amd64-BASIC-CLOUDINIT-ufs.qcow2.xz")
NETBSD_URL = "https://cdn.netbsd.org/pub/NetBSD/NetBSD-10.2/images/NetBSD-10.2-amd64-live.img.gz"
OPENBSD_MINIROOT_URL = "https://cdn.openbsd.org/pub/OpenBSD/7.8/amd64/miniroot78.img"
OPENBSD_BASE_URL = "https://cdn.openbsd.org/pub/OpenBSD/7.8/amd64/base78.tgz"
DRAGONFLY_URL = ("https://mirror-master.dragonflybsd.org/iso-images/"
                 "dfly-x86_64-6.4.2_REL.img.bz2")
FREEBSD_ARM_URL = ("https://download.freebsd.org/releases/VM-IMAGES/14.5-RELEASE/aarch64/Latest/"
                   "FreeBSD-14.5-RELEASE-arm64-aarch64-BASIC-CLOUDINIT-ufs.qcow2.xz")
NETBSD_ARM_URL = "https://cdn.netbsd.org/pub/NetBSD/NetBSD-10.2/images/NetBSD-10.2-evbarm-aarch64-install.img.gz"
OPENBSD_ARM_MINIROOT_URL = "https://cdn.openbsd.org/pub/OpenBSD/7.8/arm64/miniroot78.img"
OPENBSD_ARM_BASE_URL = "https://cdn.openbsd.org/pub/OpenBSD/7.8/arm64/base78.tgz"

TEST_C = r'''
#include <stdio.h>
int g = 4;
int add(int a, int b) { return a + b + g; }
int main(void) { printf("bsd %d %s\n", add(2, 3), "ok"); return 0; }
'''

MULTI_A = r'''
int g = 5;
int add(int a, int b) { return a + b + g; }
'''

MULTI_B = r'''
#include <stdio.h>
extern int g;
int add(int, int);
int main(void) { printf("multi %d %d\n", add(2, 3), g); return 0; }
'''

SH_LIB = r'''
extern int host_hook(int);
int g = 4;
int add(int a, int b) { return a + b + g; }
int (*fp)(int, int) = add;
int apply(int a, int b) { return fp(a, b); }
int call_hook(int x) { return host_hook(x) + 1; }
'''

SH_CLIENT = r'''
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
extern int printf(const char *, ...);
int host_hook(int x) { return x * 2; }
int main(void) {
    void *h = dlopen("/sh.so", 2);
    if (!h) { printf("dlopen err %s\n", dlerror()); return 1; }
    int (*add)(int, int) = (int (*)(int, int))dlsym(h, "add");
    int (*apply)(int, int) = (int (*)(int, int))dlsym(h, "apply");
    int (*call_hook)(int) = (int (*)(int))dlsym(h, "call_hook");
    if (!add || !apply || !call_hook) { printf("dlsym err\n"); return 2; }
    printf("sh %d %d %d\n", add(2, 3), apply(4, 5), call_hook(5));
    return 0;
}
'''

RICH_C = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int g = 7;
int add(int a, int b) { return a + b + g; }
int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
int main(void) {
    int v[4] = {4, 1, 3, 2};
    qsort(v, 4, sizeof(int), cmp);
    char *p = malloc(16);
    strcpy(p, "rich");
    printf("%s %d %d ok\n", p, add(20, 15), v[0] * 10 + v[3]);
    free(p);
    return 0;
}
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

TLS_C = r"""
#include <stdio.h>
_Thread_local int slot = 6;
static _Thread_local int zero;
int step(void) { return ++slot + zero++; }
int main(void) {
    int a = step();
    int b = step();
    printf("tls %d %d %d %d\n", a, b, slot, zero);
    return a != 7 || b != 9 || slot != 8 || zero != 2;
}
"""

TLS_MULTI_A = r"""
_Thread_local int shared_slot = 10;
static _Thread_local int shared_zero;
int bump(void) { return ++shared_slot; }
int bump_zero(void) { return ++shared_zero; }
"""

TLS_MULTI_B = r"""
#include <stdio.h>
extern _Thread_local int shared_slot;
int bump(void);
int bump_zero(void);
int main(void) {
    int a = bump();
    int z = bump_zero();
    int s = shared_slot;
    int z2 = bump_zero();
    printf("tls multi %d %d %d %d\n", a, z, s, z2);
    return a != 11 || z != 1 || s != 11 || z2 != 2;
}
"""

TLS_LIB_A = r"""
_Thread_local int lib_slot = 11;
int bump(void) { return ++lib_slot; }
int *slot_addr(void) { return &lib_slot; }
extern _Thread_local int host_slot;
int bump_host(void) { return ++host_slot; }
"""

TLS_LIB_B = r"""
_Thread_local int second_slot = 20;
int second_bump(void) { return ++second_slot; }
"""

TLS_CLIENT = r"""
#include <stdio.h>
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
_Thread_local int host_slot = 50;
int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/tmp/tls.so";
    void *h = dlopen(path, 2);
    if (!h) { printf("err %s\n", dlerror()); return 1; }
    int (*bump)(void) = (int (*)(void))dlsym(h, "bump");
    int *(*sa)(void) = (int *(*)(void))dlsym(h, "slot_addr");
    int (*sb)(void) = (int (*)(void))dlsym(h, "second_bump");
    int (*bh)(void) = (int (*)(void))dlsym(h, "bump_host");
    if (!bump || !sa || !sb || !bh) return 2;
    int a = bump();
    int b = *sa();
    int c = sb();
    host_slot += 3;
    int d = bh();
    printf("tls sh %d %d %d %d %d\n", a, b, c, d, host_slot);
    return a != 12 || b != 12 || c != 21 || d != 54 || host_slot != 54;
}
"""


def fetch(url, dest, timeout=60):
    if os.path.exists(dest) and os.path.getsize(dest) > 0:
        return
    tmp = dest + ".part"
    with urllib.request.urlopen(url, timeout=timeout) as r, open(tmp, "wb") as f:
        shutil.copyfileobj(r, f)
    os.replace(tmp, dest)


def decompress_lzma(src, dest):
    if os.path.exists(dest) and os.path.getsize(dest) > 0:
        return
    tmp = dest + ".part"
    with lzma.open(src, "rb") as r, open(tmp, "wb") as w:
        shutil.copyfileobj(r, w)
    os.replace(tmp, dest)


def decompress_gzip(src, dest):
    if os.path.exists(dest) and os.path.getsize(dest) > 0:
        return
    tmp = dest + ".part"
    with gzip.open(src, "rb") as r, open(tmp, "wb") as w:
        shutil.copyfileobj(r, w)
    os.replace(tmp, dest)


def find_aarch64_firmware():
    env = os.environ.get("CF_AARCH64_BIOS")
    if env:
        return env if os.path.exists(env) else None
    candidates = [
        "/opt/homebrew/share/qemu/edk2-aarch64-code.fd",
        "/usr/local/share/qemu/edk2-aarch64-code.fd",
        "/usr/share/qemu-efi-aarch64/QEMU_EFI.fd",
        "/usr/share/qemu-efi-aarch64/QEMU_EFI.silent.fd",
        "/usr/share/AAVMF/AAVMF_CODE.fd",
        "/usr/share/edk2/aarch64/QEMU_EFI.fd",
        "/usr/share/qemu/edk2-aarch64-code.fd",
    ]
    qemu = shutil.which("qemu-system-aarch64")
    if qemu:
        base = os.path.dirname(os.path.realpath(qemu))
        candidates.insert(0, os.path.normpath(os.path.join(
            base, "..", "share", "qemu", "edk2-aarch64-code.fd")))
    for path in candidates:
        if os.path.exists(path):
            return path
    return None


def make_seed_iso(seed_dir, iso_path):
    if os.path.exists(iso_path):
        os.unlink(iso_path)
    hdiutil = shutil.which("hdiutil")
    if hdiutil:
        r = subprocess.run([hdiutil, "makehybrid", "-iso", "-joliet",
                            "-default-volume-name", "cidata", "-o", iso_path, seed_dir],
                           capture_output=True, text=True)
        return r.returncode == 0
    for tool, args in (
        ("genisoimage", ["-quiet", "-R", "-V", "cidata", "-o", iso_path, seed_dir]),
        ("mkisofs", ["-quiet", "-R", "-V", "cidata", "-o", iso_path, seed_dir]),
        ("xorriso", ["-as", "mkisofs", "-quiet", "-R", "-V", "cidata", "-o", iso_path, seed_dir]),
    ):
        exe = shutil.which(tool)
        if exe:
            return subprocess.run([exe] + args, capture_output=True, text=True).returncode == 0
    return False


def build_artifacts(td, target, dlopen_path="/sh.so"):
    bd = os.path.join(td, target)
    os.makedirs(bd, exist_ok=True)
    a = os.path.join(bd, "a.c"); b = os.path.join(bd, "b.c")
    app = os.path.join(bd, "app.c"); lib = os.path.join(bd, "lib.c")
    cli = os.path.join(bd, "cli.c"); rich = os.path.join(bd, "rich.c")
    ra = os.path.join(bd, "ra.c"); rb = os.path.join(bd, "rb.c")
    tls = os.path.join(bd, "tls.c"); tls_a = os.path.join(bd, "tls_a.c")
    tls_b = os.path.join(bd, "tls_b.c"); tls_la = os.path.join(bd, "tls_la.c")
    tls_lb = os.path.join(bd, "tls_lb.c"); tls_cli = os.path.join(bd, "tls_cli.c")
    for path, text in ((a, MULTI_A), (b, MULTI_B), (app, TEST_C),
                       (lib, SH_LIB), (cli, SH_CLIENT.replace("/sh.so", dlopen_path)),
                       (rich, RICH_C), (ra, RELO_A), (rb, RELO_B),
                       (tls, TLS_C), (tls_a, TLS_MULTI_A), (tls_b, TLS_MULTI_B),
                       (tls_la, TLS_LIB_A), (tls_lb, TLS_LIB_B), (tls_cli, TLS_CLIENT)):
        with open(path, "w") as f:
            f.write(text)
    env = dict(os.environ, PATH="/nonexistent")
    out = {}
    cases = {
        "app": [CF, "--target=" + target, "--exe", "-o", os.path.join(bd, "app"), app],
        "dbg": [CF, "--target=" + target, "--exe", "-g", "-o", os.path.join(bd, "dbg"), app],
        "gc": [CF, "--target=" + target, "--exe", "--gc-functions", "-o",
               os.path.join(bd, "gc"), app],
        "multi": [CF, "--target=" + target, "--link", "-o", os.path.join(bd, "multi"), a, b],
        "rich": [CF, "--target=" + target, "--exe", "-o", os.path.join(bd, "rich"), rich],
        "shcli": [CF, "--target=" + target, "--exe", "-o", os.path.join(bd, "shcli"), cli],
        "relo": [CF, "--target=" + target, "--link", "-o", os.path.join(bd, "relo"), ra, rb],
        "sh.so": [CF, "--target=" + target, "--link", "-shared", "-o",
                  os.path.join(bd, "sh.so"), lib],
        "tls": [CF, "--target=" + target, "--exe", "-o", os.path.join(bd, "tls"), tls],
        "tls_multi": [CF, "--target=" + target, "--link", "-o",
                      os.path.join(bd, "tls_multi"), tls_a, tls_b],
        "tlscli": [CF, "--target=" + target, "--exe", "-o",
                   os.path.join(bd, "tlscli"), tls_cli],
        "tls.so": [CF, "--target=" + target, "--link", "-shared", "-o",
                   os.path.join(bd, "tls.so"), tls_la, tls_lb],
    }
    for name, cmd in cases.items():
        r = subprocess.run(cmd, env=env, capture_output=True, text=True)
        assert r.returncode == 0, (target, name, r.stderr)
        out[name] = os.path.join(bd, name)
    oa = os.path.join(bd, "a.o"); ob = os.path.join(bd, "b.o")
    multi_obj = os.path.join(bd, "multi_obj")
    for src, obj in ((a, oa), (b, ob)):
        r = subprocess.run([CF, "--target=" + target, "-c", "-o", obj, src],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, (target, "object", src, r.stderr)
    r = subprocess.run([CF, "--target=" + target, "--link", "-o", multi_obj, oa, ob],
                       env=env, capture_output=True, text=True)
    assert r.returncode == 0, (target, "object link", r.stderr)
    out["multi_obj"] = multi_obj
    roa = os.path.join(bd, "ra.o"); rob = os.path.join(bd, "rb.o")
    for src, obj in ((ra, roa), (rb, rob)):
        r = subprocess.run([CF, "--target=" + target, "-c", "-o", obj, src],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, (target, "relo object", src, r.stderr)
    relo_obj = os.path.join(bd, "relo_obj")
    relo_mix = os.path.join(bd, "relo_mix")
    for name, inputs in (("relo_obj", [roa, rob]), ("relo_mix", [roa, rb])):
        dst = os.path.join(bd, name)
        r = subprocess.run([CF, "--target=" + target, "--link", "-o", dst, *inputs],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, (target, name, r.stderr)
    out["relo_obj"] = relo_obj
    out["relo_mix"] = relo_mix
    tls_oa = os.path.join(bd, "tls_oa.o"); tls_ob = os.path.join(bd, "tls_ob.o")
    for src, obj in ((tls_a, tls_oa), (tls_b, tls_ob)):
        r = subprocess.run([CF, "--target=" + target, "-c", "-o", obj, src],
                           env=env, capture_output=True, text=True)
        assert r.returncode == 0, (target, "tls object", src, r.stderr)
    tls_obj = os.path.join(bd, "tls_obj")
    r = subprocess.run([CF, "--target=" + target, "--link", "-o", tls_obj, tls_oa, tls_ob],
                       env=env, capture_output=True, text=True)
    assert r.returncode == 0, (target, "tls object link", r.stderr)
    out["tls_obj"] = tls_obj
    return out

SENTINEL = b"__CFBSD_DONE__"
SENTINEL_RE = re.compile(rb"(?m)^__CFBSD_DONE__\r?$")


def check_expected(out, expected, label):
    for want in expected:
        assert want in out, f"missing {want!r} in {label} output tail:\n{out[-3500:]}"


def finish_proc(p, mon=None):
    if mon:
        try: mon.close()
        except Exception: pass
    p.kill()
    try: p.wait(timeout=5)
    except Exception: pass


BIN_NAMES = ("app", "multi", "multi_obj", "relo", "relo_obj", "relo_mix",
             "dbg", "gc", "rich", "shcli", "tls", "tls_multi", "tls_obj", "tlscli")
RUN_REPORTS = (
    ("app", "APP_RC"), ("multi", "MULTI_RC"), ("multi_obj", "OBJ_RC"),
    ("relo", "RELO_RC"), ("relo_obj", "RELO_OBJ_RC"), ("relo_mix", "RELO_MIX_RC"),
    ("dbg", "DBG_RC"), ("gc", "GC_RC"), ("rich", "RICH_RC"), ("shcli", "SH_RC"),
    ("tls", "TLS_RC"), ("tls_multi", "TLS_MULTI_RC"), ("tls_obj", "TLS_OBJ_RC"),
)


def vm_commands(src, dst, sh_dst, setup=(), tls_dst="/tmp/tls.so"):
    cmds = [c.encode() for c in setup]
    for name in BIN_NAMES:
        cmds.append(f"cp {src}{name} {dst}{name}".encode())
    if sh_dst:
        cmds.append(f"cp {src}sh.so {sh_dst}".encode())
    if tls_dst:
        cmds.append(f"cp {src}tls.so {tls_dst}".encode())
    chmod_files = [dst + n for n in BIN_NAMES]
    if sh_dst:
        chmod_files.append(sh_dst)
    if tls_dst:
        chmod_files.append(tls_dst)
    # Keep commands short: the OpenBSD/AArch64 serial console drops long lines.
    for i in range(0, len(chmod_files), 4):
        cmds.append(("chmod +x " + " ".join(chmod_files[i:i + 4])).encode())
    for name, label in RUN_REPORTS:
        cmds.append(f"{dst}{name}; echo {label}=$?".encode())
    if tls_dst:
        cmds.append(f"/bin/sh -c 'LD_PRELOAD={tls_dst} {dst}tlscli {tls_dst}'; echo TLS_SH_RC=$?".encode())
    cmds.append(b"echo __CFBSD_DONE__")
    return cmds


def boot_freebsd(image, iso, td, expected):
    cmd = [shutil.which("qemu-system-x86_64"), "-M", "q35",
           "-drive", f"file={image},if=virtio,snapshot=on",
           "-drive", f"file={iso},media=cdrom",
           "-device", "virtio-rng-pci",
           "-m", "1024", "-nographic", "-no-reboot", "-net", "none"]
    commands = vm_commands("/mnt/", "/tmp/", "/sh.so",
                           ("mkdir -p /mnt", "mount -t cd9660 /dev/cd0 /mnt"))
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; start = time.time(); stage = 0; last = time.time(); ci = 0
    try:
        import select
        while time.time() - start < 360:
            r, _, _ = select.select([p.stdout], [], [], 0.1)
            if r:
                d = os.read(p.stdout.fileno(), 4096)
                if not d: break
                buf += d
            now = time.time(); tail = buf[-600:]
            if stage == 0 and b"login:" in tail:
                time.sleep(0.3); p.stdin.write(b"root\n"); p.stdin.flush()
                stage = 1; last = now
            elif stage == 1 and b"Password:" in tail and now - last > 0.2:
                time.sleep(0.2); p.stdin.write(b"cfabric\n"); p.stdin.flush()
                stage = 2; last = now
            elif stage == 2 and b"# " in tail and now - last > 0.5:
                stage = 3; last = now; ci = 0
            elif stage == 3 and now - last > 0.35:
                if ci < len(commands):
                    p.stdin.write(commands[ci] + b"\n"); p.stdin.flush()
                    ci += 1; last = now
                elif SENTINEL_RE.search(buf):
                    time.sleep(0.5); break
    finally:
        finish_proc(p)
    out = buf.decode("utf-8", "replace")
    check_expected(out, expected, "FreeBSD")


def boot_netbsd(image, iso, td, expected):
    qmon = os.path.join(td, "qmon.nb")
    cmd = [shutil.which("qemu-system-x86_64"), "-M", "pc", "-cpu", "max", "-m", "1024",
           "-drive", f"file={image},format=raw,snapshot=on",
           "-drive", f"file={iso},media=cdrom",
           "-nographic", "-monitor", f"unix:{qmon},server=on,wait=off",
           "-no-reboot", "-net", "none"]
    commands = vm_commands("/mnt/", "/tmp/", "/sh.so",
                           ("mkdir -p /mnt", "mount -t cd9660 /dev/cd0a /mnt", "mount -u /"))
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; start = time.time(); stage = 0; last = time.time(); mon = None; ci = 0
    try:
        import select, socket
        while time.time() - start < 180:
            if mon is None and os.path.exists(qmon):
                mon = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                mon.connect(qmon); mon.settimeout(0.2)
            r, _, _ = select.select([p.stdout], [], [], 0.1)
            if r:
                d = os.read(p.stdout.fileno(), 4096)
                if not d: break
                buf += d
            now = time.time(); tail = buf[-500:]
            if stage == 0 and b"Choose an option" in buf:
                time.sleep(0.4)
                if mon:
                    mon.sendall(b"sendkey 3\n"); time.sleep(0.08); mon.sendall(b"sendkey ret\n")
                stage = 1; last = now
            elif stage == 1 and b"> " in tail and now - last > 0.4:
                p.stdin.write(b"consdev com0\r"); p.stdin.flush()
                stage = 2; last = now
            elif stage == 2 and b"> " in tail and now - last > 1.5:
                p.stdin.write(b"boot -s\r"); p.stdin.flush()
                stage = 3; last = now
            elif stage == 3 and b"Enter pathname of shell" in tail:
                time.sleep(0.3); p.stdin.write(b"\r"); p.stdin.flush()
                stage = 4; last = now
            elif stage == 4 and b"# " in tail and now - last > 0.5:
                stage = 5; last = now; ci = 0
            elif stage == 5 and now - last > 0.35:
                if ci < len(commands):
                    p.stdin.write(commands[ci] + b"\r"); p.stdin.flush()
                    ci += 1; last = now
                elif SENTINEL_RE.search(buf):
                    time.sleep(0.5); break
    finally:
        finish_proc(p, mon)
    out = buf.decode("utf-8", "replace")
    check_expected(out, expected, "NetBSD")


def boot_openbsd(image, iso, td, expected):
    cmd = [shutil.which("qemu-system-x86_64"), "-M", "pc", "-cpu", "max", "-m", "512",
           "-drive", f"file={image},format=raw,snapshot=on",
           "-drive", f"file={iso},media=cdrom",
           "-nographic", "-no-reboot", "-net", "none"]
    commands = vm_commands("/mnt/", "/tmp/", "/tmp/libsh.so.1.0",
                           ("mkdir -p /mnt /tmp /usr/libexec /usr/lib",
                            "mount -t cd9660 /dev/cd0a /mnt",
                            "ln -sf /mnt/ld.so /usr/libexec/ld.so",
                            "ln -sf /mnt/libc.so.102.0 /usr/lib/libc.so.102.0"),
                           tls_dst=None)
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; start = time.time(); stage = 0; last = time.time(); ci = 0
    try:
        import select
        while time.time() - start < 180:
            r, _, _ = select.select([p.stdout], [], [], 0.1)
            if r:
                d = os.read(p.stdout.fileno(), 4096)
                if not d: break
                buf += d
            now = time.time(); tail = buf[-500:]
            if stage == 0 and b"boot>" in tail:
                time.sleep(0.2); p.stdin.write(b"set tty com0\r"); p.stdin.flush()
                stage = 1; last = now
            elif stage == 1 and b"boot>" in tail and now - last > 0.5:
                p.stdin.write(b"boot\r"); p.stdin.flush()
                stage = 2; last = now
            elif stage == 2 and b"(S)hell?" in tail:
                time.sleep(0.2); p.stdin.write(b"S\n"); p.stdin.flush()
                stage = 3; last = now
            elif stage == 3 and b"# " in tail and now - last > 0.4:
                stage = 4; last = now; ci = 0
            elif stage == 4 and now - last > 0.35:
                if ci < len(commands):
                    p.stdin.write(commands[ci] + b"\r"); p.stdin.flush()
                    ci += 1; last = now
                elif SENTINEL_RE.search(buf):
                    time.sleep(0.5); break
    finally:
        finish_proc(p)
    out = buf.decode("utf-8", "replace")
    check_expected(out, expected, "OpenBSD")


def boot_dragonfly(image, iso, td, expected):
    qmon = os.path.join(td, "qmon.df")
    cmd = [shutil.which("qemu-system-x86_64"), "-M", "pc", "-cpu", "max", "-m", "1024",
           "-drive", f"file={image},format=raw,snapshot=on",
           "-drive", f"file={iso},media=cdrom",
           "-nographic", "-monitor", f"unix:{qmon},server=on,wait=off",
           "-no-reboot", "-net", "none"]
    commands = vm_commands("/mnt/", "/tmp/", "/sh.so",
                           ("mkdir -p /mnt", "mount -t cd9660 /dev/cd0 /mnt"))
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; mon = None; stage = 0; start = time.time(); last = time.time(); ci = 0
    try:
        import select, socket
        while time.time() - start < 210:
            if mon is None and os.path.exists(qmon):
                mon = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                mon.connect(qmon); mon.settimeout(0.2)
            r, _, _ = select.select([p.stdout], [], [], 0.1)
            if r:
                d = os.read(p.stdout.fileno(), 4096)
                if not d: break
                buf += d
            now = time.time(); tail = buf[-600:]
            if stage == 0 and b"Booting in 10 seconds" in buf:
                time.sleep(0.3)
                if mon:
                    mon.sendall(b"sendkey 9\n"); time.sleep(0.08); mon.sendall(b"sendkey ret\n")
                stage = 1; last = now
            elif stage == 1 and b"OK " in tail and now - last > 0.5:
                p.stdin.write(b"set console=comconsole\r"); p.stdin.flush()
                stage = 2; last = now
            elif stage == 2 and now - last > 2.5:
                p.stdin.write(b"boot\r"); p.stdin.flush()
                stage = 3; last = now
            elif stage == 3 and b"login:" in tail:
                time.sleep(0.3); p.stdin.write(b"root\r"); p.stdin.flush()
                stage = 4; last = now
            elif stage == 4 and b"# " in tail and now - last > 0.5:
                stage = 5; last = now; ci = 0
            elif stage == 5 and now - last > 0.35:
                if ci < len(commands):
                    p.stdin.write(commands[ci] + b"\r"); p.stdin.flush()
                    ci += 1; last = now
                elif SENTINEL_RE.search(buf):
                    time.sleep(0.5); break
    finally:
        finish_proc(p, mon)
    out = buf.decode("utf-8", "replace")
    check_expected(out, expected, "DragonFly")


def arm64_cmd(image, iso, firmware, image_extra):
    return [shutil.which("qemu-system-aarch64"), "-M", "virt", "-cpu", "cortex-a72",
            "-m", "1024", "-nographic", "-no-reboot", "-net", "none",
            "-bios", firmware,
            "-drive", f"file={image},{image_extra},snapshot=on",
            "-drive", f"if=none,id=cd0,media=cdrom,file={iso}",
            "-device", "virtio-scsi-pci", "-device", "scsi-cd,drive=cd0"]


def boot_freebsd_arm64(image, iso, td, expected, firmware):
    cmd = arm64_cmd(image, iso, firmware, "if=virtio,format=qcow2")
    cmd += ["-device", "virtio-rng-pci"]
    commands = vm_commands("/mnt/", "/tmp/", "/sh.so",
                           ("mkdir -p /mnt", "mount -t cd9660 /dev/cd0 /mnt"))
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; start = time.time(); stage = 0; last = time.time(); ci = 0
    try:
        import select
        while time.time() - start < 300:
            r, _, _ = select.select([p.stdout], [], [], 0.1)
            if r:
                d = os.read(p.stdout.fileno(), 4096)
                if not d: break
                buf += d
            now = time.time(); tail = buf[-600:]
            if stage == 0 and b"login:" in tail:
                time.sleep(0.3); p.stdin.write(b"root\n"); p.stdin.flush()
                stage = 1; last = now
            elif stage == 1 and b"Password:" in tail and now - last > 0.2:
                time.sleep(0.2); p.stdin.write(b"cfabric\n"); p.stdin.flush()
                stage = 2; last = now
            elif stage == 2 and b"# " in tail and now - last > 0.5:
                stage = 3; last = now; ci = 0
            elif stage == 3 and now - last > 0.35:
                if ci < len(commands):
                    p.stdin.write(commands[ci] + b"\n"); p.stdin.flush()
                    ci += 1; last = now
                elif SENTINEL_RE.search(buf):
                    time.sleep(0.5); break
    finally:
        finish_proc(p)
    out = buf.decode("utf-8", "replace")
    check_expected(out, expected, "FreeBSD AArch64")


def boot_netbsd_arm64(image, iso, td, expected, firmware):
    cmd = arm64_cmd(image, iso, firmware, "if=virtio,format=raw")
    commands = vm_commands("/mnt/", "/tmp/", "/sh.so",
                           ("mkdir -p /mnt", "mount -t cd9660 /dev/cd0a /mnt"))
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; start = time.time(); stage = 0; last = time.time(); ci = 0
    try:
        import select
        while time.time() - start < 210:
            r, _, _ = select.select([p.stdout], [], [], 0.1)
            if r:
                d = os.read(p.stdout.fileno(), 4096)
                if not d: break
                buf += d
            now = time.time(); tail = buf[-2000:]
            if stage == 0 and b"Terminal type" in buf:
                time.sleep(0.3); p.stdin.write(b"\r"); p.stdin.flush()
                stage = 1; last = now
            elif stage == 1 and b"Installation messages in English" in tail and now - last > 0.5:
                time.sleep(0.2); p.stdin.write(b"a\r"); p.stdin.flush()
                stage = 2; last = now
            elif stage == 2 and b"Exit Install System" in tail and now - last > 0.8:
                time.sleep(0.2); p.stdin.write(b"x\r"); p.stdin.flush()
                stage = 3; last = now
            elif stage == 3 and b"# " in tail and now - last > 1.0:
                stage = 4; last = now; ci = 0
            elif stage == 4 and now - last > 0.35:
                if ci < len(commands):
                    p.stdin.write(commands[ci] + b"\r"); p.stdin.flush()
                    ci += 1; last = now
                elif SENTINEL_RE.search(buf):
                    time.sleep(0.5); break
    finally:
        finish_proc(p)
    out = buf.decode("utf-8", "replace")
    check_expected(out, expected, "NetBSD AArch64")


def boot_openbsd_arm64(image, iso, td, expected, firmware):
    cmd = arm64_cmd(image, iso, firmware, "format=raw")
    commands = vm_commands("/mnt/", "/tmp/", "/tmp/libsh.so.1.0",
                           ("mkdir -p /mnt /tmp /usr/libexec /usr/lib",
                            "mount -t cd9660 /dev/cd0a /mnt",
                            "ln -sf /mnt/ld.so /usr/libexec/ld.so",
                            "ln -sf /mnt/libc.so.102.0 /usr/lib/libc.so.102.0"),
                           tls_dst=None)
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; start = time.time(); stage = 0; last = time.time(); ci = 0
    try:
        import select
        while time.time() - start < 180:
            r, _, _ = select.select([p.stdout], [], [], 0.1)
            if r:
                d = os.read(p.stdout.fileno(), 4096)
                if not d: break
                buf += d
            now = time.time(); tail = buf[-1500:]
            if stage == 0 and b"(S)hell?" in tail:
                time.sleep(0.2); p.stdin.write(b"S\n"); p.stdin.flush()
                stage = 1; last = now
            elif stage == 1 and b"# " in tail and now - last > 0.4:
                stage = 2; last = now; ci = 0
            elif stage == 2 and now - last > 0.35:
                if ci < len(commands):
                    p.stdin.write(commands[ci] + b"\n"); p.stdin.flush()
                    ci += 1; last = now
                elif SENTINEL_RE.search(buf):
                    time.sleep(0.5); break
    finally:
        finish_proc(p)
    out = buf.decode("utf-8", "replace")
    check_expected(out, expected, "OpenBSD AArch64")

def maybe_remove(path, keep):
    if keep:
        return
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


def main():
    if os.environ.get("CF_BSD_VM") != "1":
        print("[SKIP] set CF_BSD_VM=1 (or run `make test-bsd-vm`) to boot BSD ELF images")
        return 0
    if not os.path.exists(CF):
        print("[SKIP] cfabric not built")
        return 0
    arches = {a.strip() for a in os.environ.get("CF_BSD_ARCHES", "x86_64,aarch64").split(",")
              if a.strip()}
    want_x64 = "x86_64" in arches
    want_arm64 = "aarch64" in arches
    have_x64 = shutil.which("qemu-system-x86_64") is not None
    firmware = find_aarch64_firmware()
    have_arm64 = shutil.which("qemu-system-aarch64") is not None and firmware is not None
    run_x64 = want_x64 and have_x64
    run_arm64 = want_arm64 and have_arm64
    if not run_x64 and not run_arm64:
        if not want_x64 and not want_arm64:
            print("[SKIP] CF_BSD_ARCHES selected no architectures")
        else:
            print("[SKIP] BSD VM runtime tests need qemu-system-x86_64, "
                  "qemu-system-aarch64 and EDK2 AArch64 firmware")
        return 0
    keep_images = os.environ.get("CF_BSD_KEEP_IMAGES") == "1"
    expected_base = ("bsd 9 ok", "APP_RC=0", "multi 10 5", "MULTI_RC=0", "OBJ_RC=0",
                     "relo add mul 8 20 14", "RELO_RC=0", "RELO_OBJ_RC=0",
                     "RELO_MIX_RC=0", "DBG_RC=0", "GC_RC=0", "rich 42 14 ok",
                     "RICH_RC=0", "sh 9 13 11", "SH_RC=0", "tls 7 9 8 2", "TLS_RC=0",
                     "tls multi 11 1 11 2", "TLS_MULTI_RC=0", "TLS_OBJ_RC=0")
    # OpenBSD's ld.so has no dynamic TLS relocation support, so shared
    # objects using initial-exec TLS can't be preloaded there; executables
    # use statically resolved TP-relative offsets instead.
    expected = expected_base + ("tls sh 12 12 21 54 54", "TLS_SH_RC=0")
    try:
        with tempfile.TemporaryDirectory() as td:
            if run_x64:
                # FreeBSD cloud image.
                fd = os.path.join(CACHE, "freebsd"); os.makedirs(fd, exist_ok=True)
                fa = os.path.join(fd, "freebsd.qcow2.xz"); fi = os.path.join(fd, "freebsd.qcow2")
                fetch(FREEBSD_URL, fa); decompress_lzma(fa, fi)
                arts = build_artifacts(td, "x86_64-freebsd")
                seed = os.path.join(td, "seed-fbsd"); os.makedirs(seed)
                for n, pth in arts.items(): shutil.copy2(pth, os.path.join(seed, n))
                with open(os.path.join(seed, "meta-data"), "w") as f:
                    f.write("instance-id: cfabric-bsd-test\nlocal-hostname: cfabric-freebsd\n")
                with open(os.path.join(seed, "user-data"), "w") as f:
                    f.write("#cloud-config\nusers:\n  - name: root\n    lock_passwd: false\n"
                            "    plain_text_passwd: cfabric\n    shell: /bin/sh\n"
                            "chpasswd:\n  expire: false\n  list: |\n    root:cfabric\n"
                            "ssh_pwauth: true\ndisable_root: false\n")
                iso = os.path.join(fd, "seed.iso")
                assert make_seed_iso(seed, iso), "no ISO creation tool (hdiutil/genisoimage/xorriso)"
                boot_freebsd(fi, iso, td, expected)
                print("  [PASS] FreeBSD x86_64 ELF exe/multi/shared under QEMU")
                maybe_remove(fi, keep_images)

                # NetBSD live image (single-user shell).
                nd = os.path.join(CACHE, "netbsd"); os.makedirs(nd, exist_ok=True)
                na = os.path.join(nd, "live.img.gz"); ni = os.path.join(nd, "live.img")
                fetch(NETBSD_URL, na); decompress_gzip(na, ni)
                arts = build_artifacts(td, "x86_64-netbsd")
                seed = os.path.join(td, "seed-nbsd"); os.makedirs(seed)
                for n, pth in arts.items(): shutil.copy2(pth, os.path.join(seed, n))
                iso = os.path.join(nd, "seed.iso")
                assert make_seed_iso(seed, iso), "no ISO creation tool"
                boot_netbsd(ni, iso, td, expected)
                print("  [PASS] NetBSD x86_64 ELF exe/multi/shared under QEMU")
                maybe_remove(ni, keep_images)

                # OpenBSD miniroot + base78 libs in the ramdisk installer shell.
                od = os.path.join(CACHE, "openbsd"); os.makedirs(od, exist_ok=True)
                om = os.path.join(od, "miniroot78.img"); ob = os.path.join(od, "base78.tgz")
                fetch(OPENBSD_MINIROOT_URL, om); fetch(OPENBSD_BASE_URL, ob)
                libs = os.path.join(od, "libs"); os.makedirs(libs, exist_ok=True)
                lds = os.path.join(libs, "ld.so")
                libc = os.path.join(libs, "libc.so.102.0")
                if not (os.path.exists(lds) and os.path.exists(libc)):
                    with tarfile.open(ob, "r:gz") as tar:
                        for member, dest in (("./usr/libexec/ld.so", lds),
                                             ("./usr/lib/libc.so.102.0", libc)):
                            src = tar.extractfile(member)
                            with open(dest, "wb") as w:
                                shutil.copyfileobj(src, w)
                arts = build_artifacts(td, "x86_64-openbsd", "/tmp/libsh.so.1.0")
                seed = os.path.join(td, "seed-obsd"); os.makedirs(seed)
                for n, pth in arts.items(): shutil.copy2(pth, os.path.join(seed, n))
                shutil.copy2(lds, os.path.join(seed, "ld.so"))
                shutil.copy2(libc, os.path.join(seed, "libc.so.102.0"))
                iso = os.path.join(od, "seed.iso")
                assert make_seed_iso(seed, iso), "no ISO creation tool"
                boot_openbsd(om, iso, td, expected_base)
                print("  [PASS] OpenBSD x86_64 ELF exe/multi/shared under QEMU")

                # DragonFly live USB image.
                dd = os.path.join(CACHE, "dragonfly"); os.makedirs(dd, exist_ok=True)
                da = os.path.join(dd, "dfly.img.bz2"); di = os.path.join(dd, "dfly.img")
                fetch(DRAGONFLY_URL, da)
                if not (os.path.exists(di) and os.path.getsize(di) > 0):
                    tmp = di + ".part"
                    with open(tmp, "wb") as w:
                        subprocess.run(["bzip2", "-dc", da], stdout=w, check=True)
                    os.replace(tmp, di)
                arts = build_artifacts(td, "x86_64-dragonfly")
                seed = os.path.join(td, "seed-dfly"); os.makedirs(seed)
                for n, pth in arts.items(): shutil.copy2(pth, os.path.join(seed, n))
                iso = os.path.join(dd, "seed.iso")
                assert make_seed_iso(seed, iso), "no ISO creation tool"
                boot_dragonfly(di, iso, td, expected)
                print("  [PASS] DragonFly x86_64 ELF exe/multi/shared under QEMU")
                maybe_remove(di, keep_images)
            elif want_x64:
                print("  [SKIP] x86_64 BSD tests need qemu-system-x86_64")

            if run_arm64:
                # FreeBSD arm64 cloud image (UEFI virt machine).
                fd = os.path.join(CACHE, "freebsd-arm64"); os.makedirs(fd, exist_ok=True)
                fa = os.path.join(fd, "freebsd.qcow2.xz"); fi = os.path.join(fd, "freebsd.qcow2")
                fetch(FREEBSD_ARM_URL, fa); decompress_lzma(fa, fi)
                arts = build_artifacts(td, "aarch64-freebsd")
                seed = os.path.join(td, "seed-fbsd-arm"); os.makedirs(seed)
                for n, pth in arts.items(): shutil.copy2(pth, os.path.join(seed, n))
                with open(os.path.join(seed, "meta-data"), "w") as f:
                    f.write("instance-id: cfabric-bsd-test\nlocal-hostname: cfabric-freebsd-arm64\n")
                with open(os.path.join(seed, "user-data"), "w") as f:
                    f.write("#cloud-config\nusers:\n  - name: root\n    lock_passwd: false\n"
                            "    plain_text_passwd: cfabric\n    shell: /bin/sh\n"
                            "chpasswd:\n  expire: false\n  list: |\n    root:cfabric\n"
                            "ssh_pwauth: true\ndisable_root: false\n")
                iso = os.path.join(fd, "seed.iso")
                assert make_seed_iso(seed, iso), "no ISO creation tool"
                boot_freebsd_arm64(fi, iso, td, expected, firmware)
                print("  [PASS] FreeBSD aarch64 ELF exe/multi/shared under QEMU")
                maybe_remove(fi, keep_images)

                # NetBSD arm64 install image boots to sysinst; exit to its shell.
                nd = os.path.join(CACHE, "netbsd-arm64"); os.makedirs(nd, exist_ok=True)
                na = os.path.join(nd, "install.img.gz"); ni = os.path.join(nd, "install.img")
                fetch(NETBSD_ARM_URL, na); decompress_gzip(na, ni)
                arts = build_artifacts(td, "aarch64-netbsd")
                seed = os.path.join(td, "seed-nbsd-arm"); os.makedirs(seed)
                for n, pth in arts.items(): shutil.copy2(pth, os.path.join(seed, n))
                iso = os.path.join(nd, "seed.iso")
                assert make_seed_iso(seed, iso), "no ISO creation tool"
                boot_netbsd_arm64(ni, iso, td, expected, firmware)
                print("  [PASS] NetBSD aarch64 ELF exe/multi/shared under QEMU")
                maybe_remove(ni, keep_images)

                # OpenBSD arm64 miniroot + base78 libs in the ramdisk shell.
                od = os.path.join(CACHE, "openbsd-arm64"); os.makedirs(od, exist_ok=True)
                om = os.path.join(od, "miniroot78.img"); ob = os.path.join(od, "base78.tgz")
                fetch(OPENBSD_ARM_MINIROOT_URL, om); fetch(OPENBSD_ARM_BASE_URL, ob)
                libs = os.path.join(od, "libs"); os.makedirs(libs, exist_ok=True)
                lds = os.path.join(libs, "ld.so")
                libc = os.path.join(libs, "libc.so.102.0")
                if not (os.path.exists(lds) and os.path.exists(libc)):
                    with tarfile.open(ob, "r:gz") as tar:
                        for member, dest in (("./usr/libexec/ld.so", lds),
                                             ("./usr/lib/libc.so.102.0", libc)):
                            src = tar.extractfile(member)
                            with open(dest, "wb") as w:
                                shutil.copyfileobj(src, w)
                arts = build_artifacts(td, "aarch64-openbsd", "/tmp/libsh.so.1.0")
                seed = os.path.join(td, "seed-obsd-arm"); os.makedirs(seed)
                for n, pth in arts.items(): shutil.copy2(pth, os.path.join(seed, n))
                shutil.copy2(lds, os.path.join(seed, "ld.so"))
                shutil.copy2(libc, os.path.join(seed, "libc.so.102.0"))
                iso = os.path.join(od, "seed.iso")
                assert make_seed_iso(seed, iso), "no ISO creation tool"
                boot_openbsd_arm64(om, iso, td, expected_base, firmware)
                print("  [PASS] OpenBSD aarch64 ELF exe/multi/shared under QEMU")
            elif want_arm64:
                print("  [SKIP] aarch64 BSD tests need qemu-system-aarch64 and "
                      "EDK2 AArch64 firmware (set CF_AARCH64_BIOS to override)")
    except Exception as e:
        if isinstance(e, (urllib.error.URLError, TimeoutError, ConnectionError)):
            print("[SKIP] network unavailable:", e)
            return 0
        print("[FAIL]", e)
        return 1
    print("BSD VM ELF runtime smoke tests passed")
    return 0

if __name__ == "__main__":
    sys.exit(main())
