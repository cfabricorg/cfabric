#!/usr/bin/env python3
"""Opt-in BSD ELF runtime smoke test (BSD images under QEMU system).

Run with `CF_BSD_VM=1 python3 tests/linker/test_bsd_vm.py` (or
`make test-bsd-vm`).  Downloads/uses cached FreeBSD, NetBSD, OpenBSD and
DragonFly VM media under build/bsdvm/, injects CFabric-built ELF executables
and shared libraries through a seed ISO (or OpenBSD's ramdisk installer
shell), boots each OS with qemu-system-x86_64, runs the binaries, and checks
stdout and exit status.  Skips cleanly when QEMU, ISO tooling, network or disk
cache are unavailable.
"""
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
int g = 4;
int add(int a, int b) { return a + b + g; }
int (*fp)(int, int) = add;
int apply(int a, int b) { return fp(a, b); }
'''

SH_CLIENT = r'''
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
extern int printf(const char *, ...);
int main(void) {
    void *h = dlopen("/sh.so", 2);
    if (!h) { printf("dlopen err %s\n", dlerror()); return 1; }
    int (*add)(int, int) = (int (*)(int, int))dlsym(h, "add");
    int (*apply)(int, int) = (int (*)(int, int))dlsym(h, "apply");
    if (!add || !apply) { printf("dlsym err\n"); return 2; }
    printf("sh %d %d\n", add(2, 3), apply(4, 5));
    return 0;
}
'''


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
    a = os.path.join(td, "a.c"); b = os.path.join(td, "b.c")
    app = os.path.join(td, "app.c"); lib = os.path.join(td, "lib.c")
    cli = os.path.join(td, "cli.c")
    for path, text in ((a, MULTI_A), (b, MULTI_B), (app, TEST_C),
                       (lib, SH_LIB), (cli, SH_CLIENT.replace("/sh.so", dlopen_path))):
        with open(path, "w") as f:
            f.write(text)
    env = dict(os.environ, PATH="/nonexistent")
    out = {}
    cases = {
        "app": [CF, "--target=" + target, "--exe", "-o", os.path.join(td, "app"), app],
        "multi": [CF, "--target=" + target, "--link", "-o", os.path.join(td, "multi"), a, b],
        "shcli": [CF, "--target=" + target, "--exe", "-o", os.path.join(td, "shcli"), cli],
        "sh.so": [CF, "--target=" + target, "--link", "-shared", "-o",
                  os.path.join(td, "sh.so"), lib],
    }
    for name, cmd in cases.items():
        r = subprocess.run(cmd, env=env, capture_output=True, text=True)
        assert r.returncode == 0, (target, name, r.stderr)
        out[name] = os.path.join(td, name)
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


def boot_freebsd(image, iso, td, expected):
    cmd = [shutil.which("qemu-system-x86_64"), "-M", "q35",
           "-drive", f"file={image},if=virtio,snapshot=on",
           "-drive", f"file={iso},media=cdrom",
           "-m", "1024", "-nographic", "-no-reboot", "-net", "none"]
    commands = (b"mount -t cd9660 /dev/cd0 /mnt; "
                b"cp /mnt/app /tmp/app; cp /mnt/multi /tmp/multi; "
                b"cp /mnt/shcli /tmp/shcli; cp /mnt/sh.so /sh.so; "
                b"chmod +x /tmp/app /tmp/multi /tmp/shcli; "
                b"/tmp/app; echo APP_RC=$?; /tmp/multi; echo MULTI_RC=$?; "
                b"/tmp/shcli; echo SH_RC=$?; echo __CFBSD_DONE__\n")
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; start = time.time(); stage = 0; last = time.time()
    try:
        import select
        while time.time() - start < 240:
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
                time.sleep(0.2); p.stdin.write(commands); p.stdin.flush()
                stage = 3; last = now
            if stage == 3 and SENTINEL_RE.search(buf):
                time.sleep(1.5); break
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
    commands = (b"mkdir -p /mnt\n"
                b"mount -t cd9660 /dev/cd0a /mnt\n"
                b"mount -u /\n"
                b"cp /mnt/app /tmp/app\n"
                b"cp /mnt/multi /tmp/multi\n"
                b"cp /mnt/shcli /tmp/shcli\n"
                b"cp /mnt/sh.so /sh.so\n"
                b"chmod +x /tmp/app /tmp/multi /tmp/shcli\n"
                b"/tmp/app; echo APP_RC=$?\n"
                b"/tmp/multi; echo MULTI_RC=$?\n"
                b"/tmp/shcli; echo SH_RC=$?\n"
                b"echo __CFBSD_DONE__\n").replace(b"\n", b"\r")
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; start = time.time(); stage = 0; last = time.time(); mon = None
    try:
        import select, socket
        while time.time() - start < 120:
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
                time.sleep(0.2); p.stdin.write(commands); p.stdin.flush()
                stage = 5; last = now
            if stage == 5 and SENTINEL_RE.search(buf):
                time.sleep(1.0); break
    finally:
        finish_proc(p, mon)
    out = buf.decode("utf-8", "replace")
    check_expected(out, expected, "NetBSD")


def boot_openbsd(image, iso, td, expected):
    cmd = [shutil.which("qemu-system-x86_64"), "-M", "pc", "-cpu", "max", "-m", "512",
           "-drive", f"file={image},format=raw,snapshot=on",
           "-drive", f"file={iso},media=cdrom",
           "-nographic", "-no-reboot", "-net", "none"]
    commands = (b"mkdir -p /mnt /tmp /usr/libexec /usr/lib\n"
                b"mount -t cd9660 /dev/cd0a /mnt\n"
                b"ln -s /mnt/ld.so /usr/libexec/ld.so\n"
                b"ln -s /mnt/libc.so.102.0 /usr/lib/libc.so.102.0\n"
                b"cp /mnt/app /tmp/app\n"
                b"cp /mnt/multi /tmp/multi\n"
                b"cp /mnt/shcli /tmp/shcli\n"
                b"cp /mnt/sh.so /tmp/libsh.so.1.0\n"
                b"chmod +x /tmp/app /tmp/multi /tmp/shcli /tmp/libsh.so.1.0\n"
                b"/tmp/app; echo APP_RC=$?\n"
                b"/tmp/multi; echo MULTI_RC=$?\n"
                b"/tmp/shcli; echo SH_RC=$?\n"
                b"echo __CFBSD_DONE__\n").replace(b"\n", b"\r")
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; start = time.time(); stage = 0; last = time.time()
    try:
        import select
        while time.time() - start < 90:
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
                time.sleep(0.2); p.stdin.write(commands); p.stdin.flush()
                stage = 4; last = now
            if stage == 4 and SENTINEL_RE.search(buf):
                time.sleep(1.0); break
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
    commands = (b"mkdir -p /mnt\n"
                b"mount -t cd9660 /dev/cd0 /mnt\n"
                b"cp /mnt/app /tmp/app\n"
                b"cp /mnt/multi /tmp/multi\n"
                b"cp /mnt/shcli /tmp/shcli\n"
                b"cp /mnt/sh.so /sh.so\n"
                b"chmod +x /tmp/app /tmp/multi /tmp/shcli\n"
                b"/tmp/app\n echo APP_RC=$?\n"
                b"/tmp/multi\n echo MULTI_RC=$?\n"
                b"/tmp/shcli\n echo SH_RC=$?\n"
                b"echo __CFBSD_DONE__\n").replace(b"\n", b"\r")
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; mon = None; stage = 0; start = time.time(); last = time.time()
    try:
        import select, socket
        while time.time() - start < 150:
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
                time.sleep(0.3); p.stdin.write(commands); p.stdin.flush()
                stage = 5; last = now
            if stage == 5 and SENTINEL_RE.search(buf):
                time.sleep(1.0); break
    finally:
        finish_proc(p, mon)
    out = buf.decode("utf-8", "replace")
    check_expected(out, expected, "DragonFly")


def main():
    if os.environ.get("CF_BSD_VM") != "1":
        print("[SKIP] set CF_BSD_VM=1 (or run `make test-bsd-vm`) to boot BSD ELF images")
        return 0
    if not os.path.exists(CF):
        print("[SKIP] cfabric not built")
        return 0
    if not all(shutil.which(t) for t in ("qemu-system-x86_64",)):
        print("[SKIP] qemu-system-x86_64 is required")
        return 0
    expected = ("bsd 9 ok", "APP_RC=0", "multi 10 5", "MULTI_RC=0", "sh 9 13", "SH_RC=0")
    try:
        with tempfile.TemporaryDirectory() as td:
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

            # NetBSD live image (single-user shell).
            nd = os.path.join(CACHE, "netbsd"); os.makedirs(nd, exist_ok=True)
            na = os.path.join(nd, "live.img.gz"); ni = os.path.join(nd, "live.img")
            fetch(NETBSD_URL, na)
            if not (os.path.exists(ni) and os.path.getsize(ni) > 0):
                tmp = ni + ".part"
                with open(tmp, "wb") as w:
                    subprocess.run(["gzip", "-dc", na], stdout=w, check=True)
                os.replace(tmp, ni)
            arts = build_artifacts(td, "x86_64-netbsd")
            seed = os.path.join(td, "seed-nbsd"); os.makedirs(seed)
            for n, pth in arts.items(): shutil.copy2(pth, os.path.join(seed, n))
            iso = os.path.join(nd, "seed.iso")
            assert make_seed_iso(seed, iso), "no ISO creation tool"
            boot_netbsd(ni, iso, td, expected)
            print("  [PASS] NetBSD x86_64 ELF exe/multi/shared under QEMU")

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
            boot_openbsd(om, iso, td, expected)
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
    except Exception as e:
        if isinstance(e, (urllib.error.URLError, TimeoutError, OSError)) and "unreachable" in str(e).lower():
            print("[SKIP] network unavailable:", e)
            return 0
        print("[FAIL]", e)
        return 1
    print("BSD VM ELF runtime smoke tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
