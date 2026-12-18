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
RV64 images: FreeBSD and OpenBSD (NetBSD RV64 has no release VM image;
its startup/TLS metadata is covered by tests/linker/test_bsd_elf.py).
Set CF_BSD_ARCHES=x86_64, CF_BSD_ARCHES=aarch64 or CF_BSD_ARCHES=riscv64.
AArch64 tests need qemu-system-aarch64 and EDK2 AArch64 firmware (override
with CF_AARCH64_BIOS=/path/to/firmware.fd).  RV64 tests need
qemu-system-riscv64, OpenSBI firmware and U-Boot qemu-riscv64_smode (override
with CF_RV64_OPENSBI=/path/to/fw_dynamic.bin and CF_RV64_UBOOT=/path/to/uboot.elf;
otherwise a small Debian U-Boot package is downloaded and cached).  Set
CF_BSD_KEEP_IMAGES=1 to keep decompressed working images; otherwise they are
removed after each OS test so only the downloaded archives remain cached.
Skips cleanly when QEMU, ISO/FAT tooling, firmware, network or the disk cache
are unavailable.
"""
import gzip
import io
import lzma
import os
import re
import shutil
import struct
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
FREEBSD_RV64_URL = ("https://download.freebsd.org/releases/VM-IMAGES/14.5-RELEASE/riscv64/Latest/"
                    "FreeBSD-14.5-RELEASE-riscv-riscv64-ufs.qcow2.xz")
OPENBSD_RV64_MINIROOT_URL = "https://cdn.openbsd.org/pub/OpenBSD/7.8/riscv64/miniroot78.img"
OPENBSD_RV64_BASE_URL = "https://cdn.openbsd.org/pub/OpenBSD/7.8/riscv64/base78.tgz"
RV64_UBOOT_DEB_URL = ("https://deb.debian.org/debian/pool/main/u/u-boot/"
                      "u-boot-qemu_2025.01-3.2_all.deb")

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
static __thread int extra = 40;
int step(void) { return ++slot + zero++; }
static int local_step(void) { static _Thread_local int local = 30; return ++local; }
int main(void) {
    int a = step();
    int b = step();
    int l1 = local_step();
    int l2 = local_step();
    int ex = ++extra;
    printf("tls %d %d %d %d %d %d %d\n", a, b, slot, zero, l1, l2, ex);
    return a != 7 || b != 9 || slot != 8 || zero != 2 ||
           l1 != 31 || l2 != 32 || ex != 41;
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


TLS_DESC_LIB = r"""
_Thread_local int ext_tls;
static _Thread_local int loc_tls = 3;
int bump(void) { return ++ext_tls + ++loc_tls; }
int get_ext(void) { return ext_tls; }
int get_loc(void) { return loc_tls; }
"""

TLS_DESC_EXE = r"""
extern int printf(const char *, ...);
_Thread_local int slot = 6;
static int ls(void) { static _Thread_local int local = 30; return ++local; }
int main(void) {
    int a = slot, b = ls(), c = ls();
    printf("desc exe %d %d %d\n", a, b, c);
    return 0;
}
"""

TLS_DESC_CLIENT = r"""
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern int printf(const char *, ...);
int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/tmp/tlsdesc.so";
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
"""

TLS_DESC_EXPECTED = ("desc sh 5 1 4 7", "TLS_DESC_DL_RC=0",
                     "desc exe 6 31 32", "TLS_DESC_EXE_RC=0")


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


def find_opensbi_firmware():
    env = os.environ.get("CF_RV64_OPENSBI")
    if env:
        return env if os.path.exists(env) else None
    candidates = [
        "/opt/homebrew/share/qemu/opensbi-riscv64-generic-fw_dynamic.bin",
        "/usr/local/share/qemu/opensbi-riscv64-generic-fw_dynamic.bin",
        "/usr/share/qemu/opensbi-riscv64-generic-fw_dynamic.bin",
        "/usr/lib/riscv64-linux-gnu/opensbi/generic/fw_dynamic.bin",
        "/usr/lib/riscv64-linux-gnu/opensbi/generic/fw_jump.bin",
    ]
    qemu = shutil.which("qemu-system-riscv64")
    if qemu:
        base = os.path.dirname(os.path.realpath(qemu))
        candidates.insert(0, os.path.normpath(os.path.join(
            base, "..", "share", "qemu", "opensbi-riscv64-generic-fw_dynamic.bin")))
    for path in candidates:
        if os.path.exists(path):
            return path
    return None


def find_rv64_uboot():
    env = os.environ.get("CF_RV64_UBOOT")
    if env:
        return env if os.path.exists(env) else None
    for path in (
        "/usr/lib/u-boot/qemu-riscv64_smode/uboot.elf",
        "/usr/share/u-boot/qemu-riscv64_smode/uboot.elf",
        "/usr/local/share/u-boot/qemu-riscv64_smode/uboot.elf",
        "/opt/homebrew/share/u-boot/qemu-riscv64_smode/uboot.elf",
    ):
        if os.path.exists(path):
            return path
    return None


def extract_deb_file(deb_path, suffix, dest):
    """Extract a member from a Debian .deb (ar + data.tar.*) without dpkg."""
    data = open(deb_path, "rb").read()
    if data[:8] != b"!<arch>\n":
        return False
    pos = 8
    while pos + 60 <= len(data):
        hdr = data[pos:pos + 60]
        pos += 60
        name = hdr[:16].decode("ascii", "replace").strip()
        if name.endswith("/"):
            name = name[:-1]
        size = int(hdr[48:58].decode("ascii", "replace").strip() or "0")
        member = data[pos:pos + size]
        pos += size + (size & 1)
        if not name.startswith("data.tar."):
            continue
        with tarfile.open(fileobj=io.BytesIO(member), mode="r:*") as tar:
            for ent in tar:
                if not ent.name.endswith(suffix) or not ent.isfile():
                    continue
                src = tar.extractfile(ent)
                with open(dest, "wb") as w:
                    shutil.copyfileobj(src, w)
                return True
    return False


def prepare_rv64_firmware():
    opensbi = find_opensbi_firmware()
    if not opensbi:
        return None
    uboot = find_rv64_uboot()
    if uboot:
        return (opensbi, uboot)
    fwdir = os.path.join(CACHE, "riscv64-fw")
    os.makedirs(fwdir, exist_ok=True)
    uboot = os.path.join(fwdir, "uboot.elf")
    if os.path.exists(uboot) and os.path.getsize(uboot) > 0:
        return (opensbi, uboot)
    deb = os.path.join(fwdir, "u-boot-qemu.deb")
    try:
        fetch(RV64_UBOOT_DEB_URL, deb)
    except Exception as e:  # noqa: BLE001 - optional firmware download
        print("  [SKIP] RV64 U-Boot firmware unavailable:", e)
        return None
    if not extract_deb_file(deb, "/qemu-riscv64_smode/uboot.elf", uboot):
        print("  [SKIP] RV64 U-Boot firmware missing from package")
        return None
    return (opensbi, uboot)


def make_fat16_seed(seed_dir, img_path, size_mb=20):
    """Build a FAT16 image with LFN entries containing every file in seed_dir.

    OpenBSD/riscv64 RAMDISK lacks CD9660 but includes MSDOSFS, so riscv64
    seeds use this small VFAT image instead of an ISO9660 disc.
    """
    bytes_per_sector = 512
    total_sectors = size_mb * 1024 * 1024 // bytes_per_sector
    reserved = 1
    num_fats = 2
    root_entries = 512
    root_sectors = (root_entries * 32 + bytes_per_sector - 1) // bytes_per_sector
    sectors_per_cluster = 1
    spf = 1
    while True:
        data_sectors = total_sectors - reserved - num_fats * spf - root_sectors
        clusters = data_sectors // sectors_per_cluster
        need = ((clusters + 2) * 2 + bytes_per_sector - 1) // bytes_per_sector
        if need <= spf:
            break
        spf = need
    if clusters < 4085:  # FAT16 cluster-count floor
        raise AssertionError(("FAT seed too small for FAT16", clusters))
    fat = [0] * (spf * bytes_per_sector // 2)
    fat[0] = 0xFFF8
    fat[1] = 0xFFFF
    next_cluster = 2
    dir_entries = []
    file_data = []
    names = sorted(os.listdir(seed_dir))
    for idx, name in enumerate(names):
        path = os.path.join(seed_dir, name)
        if not os.path.isfile(path):
            continue
        blob = open(path, "rb").read()
        nclusters = max(1, (len(blob) + bytes_per_sector * sectors_per_cluster - 1) //
                        (bytes_per_sector * sectors_per_cluster))
        start = next_cluster
        if start + nclusters >= len(fat):
            raise AssertionError("FAT seed capacity exceeded")
        for n in range(nclusters):
            c = start + n
            fat[c] = 0xFFFF if n == nclusters - 1 else c + 1
        next_cluster += nclusters
        file_data.append((start, blob))
        alias = ("F%07d" % idx).encode("ascii")
        assert len(alias) == 8
        short11 = alias + b"   "
        checksum = 0
        for bval in short11:
            checksum = (((checksum & 1) << 7) + (checksum >> 1) + bval) & 0xFF
        chars = [ord(c) for c in name]
        nchunks = max(1, (len(chars) + 12) // 13)
        for seq in range(nchunks, 0, -1):
            chunk = chars[(seq - 1) * 13:seq * 13]
            if len(chunk) < 13:
                chunk = chunk + [0] + [0xFFFF] * (12 - len(chunk))
            ent = bytearray(32)
            ent[0] = (seq | (0x40 if seq == nchunks else 0)) & 0xFF
            for off, cs in ((1, chunk[0:5]), (14, chunk[5:11]), (28, chunk[11:13])):
                for j, ch in enumerate(cs):
                    struct.pack_into("<H", ent, off + 2 * j, ch)
            ent[11] = 0x0F
            ent[12] = 0
            ent[13] = checksum
            ent[26] = 0
            ent[27] = 0
            dir_entries.append(bytes(ent))
        se = bytearray(32)
        se[0:11] = short11
        se[11] = 0x20
        fat_date = ((2026 - 1980) << 9) | (1 << 5) | 1
        struct.pack_into("<H", se, 14, 0)
        struct.pack_into("<H", se, 16, fat_date)
        struct.pack_into("<H", se, 18, fat_date)
        struct.pack_into("<H", se, 20, 0)
        struct.pack_into("<H", se, 22, 0)
        struct.pack_into("<H", se, 24, fat_date)
        struct.pack_into("<H", se, 26, start & 0xFFFF)
        struct.pack_into("<I", se, 28, len(blob))
        dir_entries.append(bytes(se))
    if len(dir_entries) > root_entries:
        raise AssertionError("too many FAT root entries")
    img = bytearray(total_sectors * bytes_per_sector)
    bs = bytearray(512)
    bs[0:3] = b"\xeb\x3c\x90"
    bs[3:11] = b"MSWIN4.1"
    struct.pack_into("<H", bs, 11, bytes_per_sector)
    bs[13] = sectors_per_cluster
    struct.pack_into("<H", bs, 14, reserved)
    bs[16] = num_fats
    struct.pack_into("<H", bs, 17, root_entries)
    struct.pack_into("<H", bs, 19, total_sectors if total_sectors < 65536 else 0)
    bs[21] = 0xF8
    struct.pack_into("<H", bs, 22, spf)
    struct.pack_into("<H", bs, 24, 63)
    struct.pack_into("<H", bs, 26, 255)
    struct.pack_into("<I", bs, 28, 0)
    struct.pack_into("<I", bs, 32, 0 if total_sectors < 65536 else total_sectors)
    bs[36] = 0x80
    bs[38] = 0x29
    struct.pack_into("<I", bs, 39, 0x12345678)
    bs[43:54] = b"CFSEED     "
    bs[54:62] = b"FAT16   "
    bs[510:512] = b"\x55\xaa"
    img[0:512] = bs
    fat_bytes = bytearray(len(fat) * 2)
    for i, val in enumerate(fat):
        struct.pack_into("<H", fat_bytes, i * 2, val)
    for copy in range(num_fats):
        off = (reserved + copy * spf) * bytes_per_sector
        img[off:off + len(fat_bytes)] = fat_bytes
    root_off = (reserved + num_fats * spf) * bytes_per_sector
    root_blob = b"".join(dir_entries)
    img[root_off:root_off + len(root_blob)] = root_blob
    data_start = reserved + num_fats * spf + root_sectors
    for start, blob in file_data:
        off = (data_start + (start - 2) * sectors_per_cluster) * bytes_per_sector
        img[off:off + len(blob)] = blob
    with open(img_path, "wb") as f:
        f.write(img)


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


def elf_rela_types(data):
    """Return relocation types present in all SHT_RELA sections of an ELF64 object."""
    if len(data) < 64 or data[:5] != b"\x7fELF\x02":
        return set()
    shoff = struct.unpack_from("<Q", data, 40)[0]
    shentsize, shnum = struct.unpack_from("<HH", data, 58)
    types = set()
    for i in range(shnum):
        sh = shoff + i * shentsize
        if sh + 64 > len(data):
            break
        if struct.unpack_from("<I", data, sh + 4)[0] != 4:
            continue
        off, size = struct.unpack_from("<QQ", data, sh + 24)
        for pos in range(0, size - 23, 24):
            if off + pos + 24 > len(data):
                break
            info = struct.unpack_from("<Q", data, off + pos + 8)[0]
            types.add(info & 0xffffffff)
    return types


def build_tlsdesc_artifacts(td, target):
    """Optionally build TLSDESC shared/exe/client artifacts for BSD loaders."""
    arch = target.split("-", 1)[0]
    if not (target.endswith("-freebsd") or target.endswith("-netbsd")):
        return {}
    if arch not in ("x86_64", "aarch64", "riscv64"):
        return {}
    expected_types = {"x86_64": 34, "aarch64": 562, "riscv64": 62}
    clang = shutil.which("clang")
    candidates = []
    if clang:
        triple = {"x86_64": "x86_64-linux-gnu",
                  "aarch64": "aarch64-linux-gnu",
                  "riscv64": "riscv64-linux-gnu"}[arch]
        flags = ["--target=" + triple, "-fPIC", "-O1"]
        if arch == "x86_64":
            flags.append("-mtls-dialect=gnu2")
        elif arch == "riscv64":
            flags.append("-mtls-dialect=desc")
        candidates.append([clang] + flags)
    if arch == "riscv64":
        for ccname in ("riscv64-linux-gnu-gcc", "riscv64-elf-gcc"):
            cc = shutil.which(ccname)
            if cc:
                candidates.append([cc, "-fPIC", "-O1", "-mtls-dialect=desc"])
    bd = os.path.join(td, target + "-tlsdesc")
    os.makedirs(bd, exist_ok=True)
    libc = os.path.join(bd, "lib.c")
    exec_c = os.path.join(bd, "exe.c")
    cli_c = os.path.join(bd, "cli.c")
    with open(libc, "w") as f: f.write(TLS_DESC_LIB)
    with open(exec_c, "w") as f: f.write(TLS_DESC_EXE)
    with open(cli_c, "w") as f: f.write(TLS_DESC_CLIENT)
    chosen = None
    lib_obj = os.path.join(bd, "lib.o")
    exe_obj = os.path.join(bd, "exe.o")
    for compiler in candidates:
        r = subprocess.run(compiler + ["-c", libc, "-o", lib_obj],
                           capture_output=True, text=True)
        if r.returncode != 0:
            continue
        if expected_types[arch] not in elf_rela_types(open(lib_obj, "rb").read()):
            continue
        r = subprocess.run(compiler + ["-c", exec_c, "-o", exe_obj],
                           capture_output=True, text=True)
        if r.returncode != 0:
            continue
        chosen = compiler
        break
    if chosen is None:
        print(f"  [SKIP] {target} compiler TLSDESC objects unavailable")
        return {}
    env = dict(os.environ, PATH="/nonexistent")
    so = os.path.join(bd, "tlsdesc.so")
    exe = os.path.join(bd, "tlsdesc_exe")
    cli = os.path.join(bd, "tlsdesc_cli")
    for args, what in (
        (["--link", "-shared", "-o", so, lib_obj], "shared"),
        (["--link", "-o", exe, exe_obj], "executable"),
        (["--exe", "-o", cli, cli_c], "client"),
    ):
        r = subprocess.run([CF, "--target=" + target] + args, env=env,
                           capture_output=True, text=True)
        assert r.returncode == 0, (target, "TLSDESC " + what, r.stderr)
    return {"tlsdesc.so": so, "tlsdesc_exe": exe, "tlsdesc_cli": cli}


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
    out.update(build_tlsdesc_artifacts(td, target))
    return out

SENTINEL = b"__CFBSD_DONE__"
SENTINEL_RE = re.compile(rb"(?m)^__CFBSD_DONE__\r?$")


def tlsdesc_loader_unsupported(out):
    low = out.lower()
    return ("unsupported relocation type" in low or
            "unsupported relocation" in low or
            "tlsdesc" in low and "not supported" in low)


def check_expected(out, expected, label):
    skip_tlsdesc = tlsdesc_loader_unsupported(out)
    reported = False
    for want in expected:
        if skip_tlsdesc and want in TLS_DESC_EXPECTED:
            if not reported:
                print(f"  [SKIP] {label} TLSDESC loader support unavailable")
                reported = True
            continue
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


def vm_commands(src, dst, sh_dst, setup=(), tls_dst="/tmp/tls.so", tlsdesc=False):
    cmds = [c.encode() for c in setup]
    for name in BIN_NAMES:
        cmds.append(f"cp {src}{name} {dst}{name}".encode())
    if sh_dst:
        cmds.append(f"cp {src}sh.so {sh_dst}".encode())
    if tls_dst:
        cmds.append(f"cp {src}tls.so {tls_dst}".encode())
    if tlsdesc:
        for name in ("tlsdesc.so", "tlsdesc_cli", "tlsdesc_exe"):
            cmds.append(f"cp {src}{name} {dst}{name}".encode())
    chmod_files = [dst + n for n in BIN_NAMES]
    if sh_dst:
        chmod_files.append(sh_dst)
    if tls_dst:
        chmod_files.append(tls_dst)
    if tlsdesc:
        chmod_files.extend(dst + n for n in ("tlsdesc.so", "tlsdesc_cli", "tlsdesc_exe"))
    # Keep commands short: the OpenBSD/AArch64 serial console drops long lines.
    for i in range(0, len(chmod_files), 4):
        cmds.append(("chmod +x " + " ".join(chmod_files[i:i + 4])).encode())
    for name, label in RUN_REPORTS:
        cmds.append(f"{dst}{name}; echo {label}=$?".encode())
    if tls_dst:
        cmds.append(f"{dst}tlscli {tls_dst}; echo TLS_DL_RC=$?".encode())
        cmds.append(f"/bin/sh -c 'LD_PRELOAD={tls_dst} {dst}tlscli {tls_dst}'; echo TLS_SH_RC=$?".encode())
    if tlsdesc:
        cmds.append(f"{dst}tlsdesc_cli {dst}tlsdesc.so; echo TLS_DESC_DL_RC=$?".encode())
        cmds.append(f"{dst}tlsdesc_exe; echo TLS_DESC_EXE_RC=$?".encode())
    cmds.append(b"echo __CFBSD_DONE__")
    return cmds


def boot_freebsd(image, iso, td, expected, tlsdesc=False):
    cmd = [shutil.which("qemu-system-x86_64"), "-M", "q35",
           "-drive", f"file={image},if=virtio,snapshot=on",
           "-drive", f"file={iso},media=cdrom",
           "-device", "virtio-rng-pci",
           "-m", "1024", "-nographic", "-no-reboot", "-net", "none"]
    commands = vm_commands("/mnt/", "/tmp/", "/sh.so",
                           ("mkdir -p /mnt", "mount -t cd9660 /dev/cd0 /mnt"), tlsdesc=tlsdesc)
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


def boot_netbsd(image, iso, td, expected, tlsdesc=False):
    qmon = os.path.join(td, "qmon.nb")
    cmd = [shutil.which("qemu-system-x86_64"), "-M", "pc", "-cpu", "max", "-m", "1024",
           "-drive", f"file={image},format=raw,snapshot=on",
           "-drive", f"file={iso},media=cdrom",
           "-nographic", "-monitor", f"unix:{qmon},server=on,wait=off",
           "-no-reboot", "-net", "none"]
    commands = vm_commands("/mnt/", "/tmp/", "/sh.so",
                           ("mkdir -p /mnt", "mount -t cd9660 /dev/cd0a /mnt", "mount -u /"), tlsdesc=tlsdesc)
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


def boot_dragonfly(image, iso, td, expected, tlsdesc=False):
    timeout = float(os.environ.get("CF_BSD_DRAGONFLY_TIMEOUT", "300"))
    qmon = os.path.join(td, "qmon.df")
    cmd = [shutil.which("qemu-system-x86_64"), "-M", "pc", "-cpu", "max", "-m", "1024",
           "-drive", f"file={image},format=raw,snapshot=on",
           "-drive", f"file={iso},media=cdrom",
           "-nographic", "-monitor", f"unix:{qmon},server=on,wait=off",
           "-no-reboot", "-net", "none"]
    commands = vm_commands("/mnt/", "/tmp/", "/sh.so",
                           ("mkdir -p /mnt", "mount -t cd9660 /dev/cd0 /mnt"), tlsdesc=tlsdesc)
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; mon = None; stage = 0; start = time.time(); last = time.time(); ci = 0
    try:
        import select, socket
        while time.time() - start < timeout:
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


def boot_freebsd_riscv64(image, iso, td, expected, firmware, tlsdesc=False):
    opensbi, uboot = firmware
    cmd = [shutil.which("qemu-system-riscv64"), "-M", "virt", "-cpu", "rv64",
           "-m", "1024", "-smp", "2", "-nographic", "-no-reboot", "-net", "none",
           "-bios", opensbi, "-kernel", uboot,
           "-drive", f"file={image},format=qcow2,if=virtio,snapshot=on",
           "-drive", f"file={iso},format=raw,if=virtio,readonly=on",
           "-device", "virtio-rng-pci"]
    commands = vm_commands("/mnt/", "/tmp/", "/sh.so",
                           ("mkdir -p /mnt", "mount -t cd9660 /dev/vtbd1 /mnt"), tlsdesc=tlsdesc)
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    buf = b""; start = time.time(); stage = 0; last = time.time(); ci = 0
    try:
        import select
        while time.time() - start < 240:
            r, _, _ = select.select([p.stdout], [], [], 0.1)
            if r:
                d = os.read(p.stdout.fileno(), 4096)
                if not d: break
                buf += d
            now = time.time(); tail = buf[-1200:]
            if stage == 0 and b"login:" in tail:
                time.sleep(0.3); p.stdin.write(b"root\n"); p.stdin.flush()
                stage = 1; last = now
            elif stage == 1 and b"root@freebsd" in tail and now - last > 0.5:
                stage = 2; last = now; ci = 0
            elif stage == 2 and now - last > 0.4:
                if ci < len(commands):
                    p.stdin.write(commands[ci] + b"\n"); p.stdin.flush()
                    ci += 1; last = now
                elif SENTINEL_RE.search(buf):
                    time.sleep(0.5); break
    finally:
        finish_proc(p)
    out = buf.decode("utf-8", "replace")
    check_expected(out, expected, "FreeBSD riscv64")


def boot_openbsd_riscv64(image, fat_img, td, expected, firmware):
    opensbi, uboot = firmware
    cmd = [shutil.which("qemu-system-riscv64"), "-M", "virt", "-cpu", "rv64",
           "-m", "1024", "-smp", "2", "-nographic", "-no-reboot", "-net", "none",
           "-bios", opensbi, "-kernel", uboot,
           "-drive", f"file={image},format=raw,if=virtio,snapshot=on",
           "-drive", f"file={fat_img},format=raw,if=virtio,readonly=on"]
    setup = (
        "cd /dev && sh MAKEDEV sd1",
        "mkdir -p /mnt /usr/libexec /usr/lib",
        "mount -t msdos -o ro /dev/sd1i /mnt",
        "cp /mnt/ld.so /usr/libexec/ld.so",
        "chmod +x /usr/libexec/ld.so",
        "cp /mnt/libc.so.102.0 /usr/lib/libc.so.102.0",
    )
    commands = vm_commands("/mnt/", "/tmp/", "/tmp/libsh.so.1.0",
                           setup=setup, tls_dst=None)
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
            elif stage == 2 and now - last > 0.45:
                if ci < len(commands):
                    p.stdin.write(commands[ci] + b"\n"); p.stdin.flush()
                    ci += 1; last = now
                elif SENTINEL_RE.search(buf):
                    time.sleep(0.5); break
    finally:
        finish_proc(p)
    out = buf.decode("utf-8", "replace")
    check_expected(out, expected, "OpenBSD riscv64")


def arm64_cmd(image, iso, firmware, image_extra):
    return [shutil.which("qemu-system-aarch64"), "-M", "virt", "-cpu", "cortex-a72",
            "-m", "1024", "-nographic", "-no-reboot", "-net", "none",
            "-bios", firmware,
            "-drive", f"file={image},{image_extra},snapshot=on",
            "-drive", f"if=none,id=cd0,media=cdrom,file={iso}",
            "-device", "virtio-scsi-pci", "-device", "scsi-cd,drive=cd0"]


def boot_freebsd_arm64(image, iso, td, expected, firmware, tlsdesc=False):
    cmd = arm64_cmd(image, iso, firmware, "if=virtio,format=qcow2")
    cmd += ["-device", "virtio-rng-pci"]
    commands = vm_commands("/mnt/", "/tmp/", "/sh.so",
                           ("mkdir -p /mnt", "mount -t cd9660 /dev/cd0 /mnt"), tlsdesc=tlsdesc)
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


def boot_netbsd_arm64(image, iso, td, expected, firmware, tlsdesc=False):
    cmd = arm64_cmd(image, iso, firmware, "if=virtio,format=raw")
    commands = vm_commands("/mnt/", "/tmp/", "/sh.so",
                           ("mkdir -p /mnt", "mount -t cd9660 /dev/cd0a /mnt"), tlsdesc=tlsdesc)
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

def retry_boot(fn, *args, attempts=None, **kwargs):
    """Run a VM boot helper, retrying transient boot timeouts."""
    if attempts is None:
        attempts = max(1, int(os.environ.get("CF_BSD_RETRIES", "2")))
    last = None
    for n in range(attempts):
        try:
            return fn(*args, **kwargs)
        except AssertionError as e:
            last = e
            if n + 1 < attempts:
                time.sleep(1)
    raise last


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
    arches = {a.strip() for a in os.environ.get(
        "CF_BSD_ARCHES", "x86_64,aarch64,riscv64").split(",") if a.strip()}
    want_x64 = "x86_64" in arches
    want_arm64 = "aarch64" in arches
    want_rv64 = "riscv64" in arches
    have_x64 = shutil.which("qemu-system-x86_64") is not None
    firmware = find_aarch64_firmware()
    have_arm64 = shutil.which("qemu-system-aarch64") is not None and firmware is not None
    have_rv64_qemu = shutil.which("qemu-system-riscv64") is not None
    run_x64 = want_x64 and have_x64
    run_arm64 = want_arm64 and have_arm64
    run_rv64 = want_rv64 and have_rv64_qemu
    known = {"x86_64", "aarch64", "riscv64"}
    if not (arches & known):
        print("[SKIP] CF_BSD_ARCHES selected no architectures")
        return 0
    if not run_x64 and not run_arm64 and not run_rv64:
        print("[SKIP] BSD VM runtime tests need qemu-system-x86_64, "
              "qemu-system-aarch64/EDK2 firmware and qemu-system-riscv64")
        return 0
    keep_images = os.environ.get("CF_BSD_KEEP_IMAGES") == "1"
    expected_base = ("bsd 9 ok", "APP_RC=0", "multi 10 5", "MULTI_RC=0", "OBJ_RC=0",
                     "relo add mul 8 20 14", "RELO_RC=0", "RELO_OBJ_RC=0",
                     "RELO_MIX_RC=0", "DBG_RC=0", "GC_RC=0", "rich 42 14 ok",
                     "RICH_RC=0", "sh 9 13 11", "SH_RC=0",
                     "tls 7 9 8 2 31 32 41", "TLS_RC=0",
                     "tls multi 11 1 11 2", "TLS_MULTI_RC=0", "TLS_OBJ_RC=0")
    # OpenBSD's ld.so has no dynamic TLS relocation support, so shared
    # objects using initial-exec TLS can't be preloaded there; executables
    # use statically resolved TP-relative offsets instead.
    expected = expected_base + ("tls sh 12 12 21 54 54", "TLS_DL_RC=0",
                                "tls sh 12 12 21 54 54", "TLS_SH_RC=0")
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
                retry_boot(boot_freebsd, fi, iso, td, expected + (TLS_DESC_EXPECTED if "tlsdesc_cli" in arts else ()), tlsdesc="tlsdesc_cli" in arts)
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
                retry_boot(boot_netbsd, ni, iso, td, expected + (TLS_DESC_EXPECTED if "tlsdesc_cli" in arts else ()), tlsdesc="tlsdesc_cli" in arts)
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
                retry_boot(boot_openbsd, om, iso, td, expected_base)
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
                retry_boot(boot_dragonfly, di, iso, td, expected + (TLS_DESC_EXPECTED if "tlsdesc_cli" in arts else ()), tlsdesc="tlsdesc_cli" in arts)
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
                retry_boot(boot_freebsd_arm64, fi, iso, td, expected + (TLS_DESC_EXPECTED if "tlsdesc_cli" in arts else ()), firmware, tlsdesc="tlsdesc_cli" in arts)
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
                retry_boot(boot_netbsd_arm64, ni, iso, td, expected + (TLS_DESC_EXPECTED if "tlsdesc_cli" in arts else ()), firmware, tlsdesc="tlsdesc_cli" in arts)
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
                retry_boot(boot_openbsd_arm64, om, iso, td, expected_base, firmware)
                print("  [PASS] OpenBSD aarch64 ELF exe/multi/shared under QEMU")
            elif want_arm64:
                print("  [SKIP] aarch64 BSD tests need qemu-system-aarch64 and "
                      "EDK2 AArch64 firmware (set CF_AARCH64_BIOS to override)")

            if run_rv64:
                rv64_fw = prepare_rv64_firmware()
                if rv64_fw is None:
                    print("  [SKIP] riscv64 BSD tests need qemu-system-riscv64, "
                          "OpenSBI and U-Boot firmware (set CF_RV64_OPENSBI/"
                          "CF_RV64_UBOOT to override)")
                else:
                    # FreeBSD riscv64 cloud image, booted through OpenSBI + U-Boot.
                    fd = os.path.join(CACHE, "freebsd-riscv64")
                    os.makedirs(fd, exist_ok=True)
                    fa = os.path.join(fd, "freebsd.qcow2.xz")
                    fi = os.path.join(fd, "freebsd.qcow2")
                    fetch(FREEBSD_RV64_URL, fa); decompress_lzma(fa, fi)
                    arts = build_artifacts(td, "riscv64-freebsd")
                    seed = os.path.join(td, "seed-fbsd-rv64"); os.makedirs(seed)
                    for n, pth in arts.items():
                        shutil.copy2(pth, os.path.join(seed, n))
                    iso = os.path.join(fd, "seed.iso")
                    assert make_seed_iso(seed, iso), "no ISO creation tool"
                    retry_boot(boot_freebsd_riscv64, fi, iso, td, expected + (TLS_DESC_EXPECTED if "tlsdesc_cli" in arts else ()), rv64_fw, tlsdesc="tlsdesc_cli" in arts)
                    print("  [PASS] FreeBSD riscv64 ELF exe/multi/shared under QEMU")
                    maybe_remove(fi, keep_images)

                    # OpenBSD riscv64 miniroot + base78 libs; RAMDISK lacks CD9660
                    # but has MSDOSFS, so the seed is a small VFAT image.
                    od = os.path.join(CACHE, "openbsd-riscv64")
                    os.makedirs(od, exist_ok=True)
                    om = os.path.join(od, "miniroot78.img")
                    ob = os.path.join(od, "base78.tgz")
                    fetch(OPENBSD_RV64_MINIROOT_URL, om)
                    fetch(OPENBSD_RV64_BASE_URL, ob)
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
                    arts = build_artifacts(td, "riscv64-openbsd", "/tmp/libsh.so.1.0")
                    seed = os.path.join(td, "seed-obsd-rv64"); os.makedirs(seed)
                    for n, pth in arts.items():
                        shutil.copy2(pth, os.path.join(seed, n))
                    shutil.copy2(lds, os.path.join(seed, "ld.so"))
                    shutil.copy2(libc, os.path.join(seed, "libc.so.102.0"))
                    fat = os.path.join(od, "seed-fat.img")
                    make_fat16_seed(seed, fat)
                    retry_boot(boot_openbsd_riscv64, om, fat, td, expected_base, rv64_fw)
                    print("  [PASS] OpenBSD riscv64 ELF exe/multi/shared under QEMU")
                    print("  [SKIP] NetBSD riscv64 has no release VM image; "
                          "its startup/TLS metadata is checked structurally")
            elif want_rv64:
                print("  [SKIP] riscv64 BSD tests need qemu-system-riscv64")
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
