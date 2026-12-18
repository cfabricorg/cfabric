# BSD VM Runtime Tests

CFabric's self-contained ELF writers emit executables, multi-TU images and
shared libraries for FreeBSD, NetBSD, OpenBSD and DragonFly on x86-64 and
AArch64, plus FreeBSD, NetBSD and OpenBSD on RV64. The structural tests
(`tests/linker/test_bsd_elf.py`) check their ELF headers, notes, dynamic
tables, entry symbols and RV64 BSD startup imports/variables on the host.
`tests/linker/test_bsd_vm.py` goes further and boots each image on a real BSD
system under QEMU, then runs:

- a single-TU executable that calls `printf`,
- a multi-TU `--link` executable,
- pointer tables, function/string pointers and structured initializers
  (`--link`, `.o` round trip and mixed `.o` + `.c` link),
- a `.o` object round trip (`-c` each TU, then `--link a.o b.o`),
- a `-g` executable and a `--gc-functions` executable,
- a richer libc/global-pointer program (`malloc`, `qsort`, `strcpy`),
- a `--link -shared` library loaded with `dlopen`/`dlsym`, including a symbol
  interposed from the main executable (`host_hook` defined in the client and
  called by the shared library),
- TLS executables, object-linked/multi-TU TLS, and (on FreeBSD, NetBSD and
  DragonFly) a multi-TU shared TLS library loaded with `dlopen` as well as
  preloaded at startup (`LD_PRELOAD`). These exercise `PT_TLS`,
  `.tdata`/`.tbss`, `STT_TLS` symbols, GNU `__thread` and block-scope static
  TLS. FreeBSD/NetBSD/DragonFly shared libraries use general-dynamic TLS
  (GOT `tls_index` pairs, DTPMOD/DTPREL dynamic relocations and
  `__tls_get_addr`), while executables retain initial-exec TPOFF/TPREL
  relocations. OpenBSD executables resolve TP-relative GOT slots to static
  offsets at link time because OpenBSD's `ld.so` rejects TLS dynamic
  relocations; OpenBSD shared TLS libraries remain initial-exec and are built
  and structurally checked but not preloaded or `dlopen`ed in the VM test
  because its loader cannot relocate them. TLSDESC objects from compiler
  toolchains are accepted by the non-OpenBSD BSD writers (OpenBSD rejects
  them); the suite optionally builds FreeBSD/NetBSD TLSDESC shared, executable
  and dlopen client artifacts when a cross compiler produces TLSDESC relocs.
  All BSD VM boot helpers use configurable retries (`CF_BSD_RETRIES`,
  `CF_BSD_DRAGONFLY_TIMEOUT`), and helper unit tests cover FAT16 seeds,
  firmware extraction/cache, decompression and retry behavior. The runtime
  check skips cleanly when a BSD loader rejects TLSDESC relocations (FreeBSD
  14.5 x86-64 reports `Unsupported relocation type 36`).

Coverage:

| Architecture | FreeBSD | NetBSD | OpenBSD | DragonFly |
| --- | :---: | :---: | :---: | :---: |
| x86-64 | yes | yes | yes | yes |
| AArch64 | yes | yes | yes | n/a (x86-64 only) |
| RV64 | yes | metadata only | yes | n/a |

RV64 BSD executables use the native OS startup path: FreeBSD calls
`__libc_start1` and exports `environ`/`__progname`, NetBSD calls `_libc_init`
and sets its `ps_strings` globals, and OpenBSD calls `_csu_finish`, emits
`PT_PHDR`/`PT_NOTE` for the OpenBSD ident note, and resolves executable TLS GOT
slots to static TP-relative offsets. NetBSD RV64 has no release VM image in the
current suite, so its startup and TLS metadata are checked structurally by
`tests/linker/test_bsd_elf.py`.

## Running locally

The suite is opt-in because it downloads several VM images and boots full
operating systems under emulation:

```sh
make test-bsd-vm
```

or directly:

```sh
CF_BSD_VM=1 python3 tests/linker/test_bsd_vm.py
```

Run only one architecture when iterating:

```sh
CF_BSD_VM=1 CF_BSD_ARCHES=x86_64  python3 tests/linker/test_bsd_vm.py
CF_BSD_VM=1 CF_BSD_ARCHES=aarch64 python3 tests/linker/test_bsd_vm.py
CF_BSD_VM=1 CF_BSD_ARCHES=riscv64 python3 tests/linker/test_bsd_vm.py
```

Requirements:

- `qemu-system-x86_64` for the x86-64 images.
- `qemu-system-aarch64` plus EDK2 AArch64 firmware for the AArch64 images
  (on macOS via Homebrew QEMU: `/opt/homebrew/share/qemu/edk2-aarch64-code.fd`;
  on Debian/Ubuntu the `qemu-efi-aarch64` package, or set
  `CF_AARCH64_BIOS=/path/to/firmware.fd`).
- `qemu-system-riscv64`, OpenSBI firmware and U-Boot `qemu-riscv64_smode` for
  RV64 (override with `CF_RV64_OPENSBI` / `CF_RV64_UBOOT`; otherwise the script
  finds bundled OpenSBI and downloads/caches a small Debian U-Boot package).
- An ISO creation tool (`hdiutil` on macOS, or `genisoimage`/`mkisofs`/`xorriso`
  on other hosts) for the x86-64/AArch64 cloud-init and FreeBSD RV64 seeds.
  OpenBSD RV64 seeds are generated directly as a FAT16/VFAT image because its
  RAMDISK kernel includes MSDOSFS but not CD9660.
- Network access on the first run to download the BSD images.

If a required tool, firmware or image is unavailable, the script skips the
affected architecture cleanly instead of failing. The test runtime also needs
the target install's libc and dynamic loader, which it extracts from the
downloaded BSD base archive into the cache.

## Cache layout

Everything downloaded or extracted lives under `build/bsdvm/` (git-ignored):

```
build/bsdvm/
  freebsd/
    freebsd.qcow2.xz       FreeBSD 14.5 amd64 cloud image download
    freebsd.qcow2          decompressed working image
    seed.iso               generated cloud-init seed ISO
  freebsd-arm64/
    freebsd.qcow2.xz       FreeBSD 14.5 aarch64 cloud image download
    freebsd.qcow2          decompressed working image
    seed.iso               generated cloud-init seed ISO
  netbsd/
    live.img.gz            NetBSD 10.2 amd64 live image download
    live.img               decompressed working image
    seed.iso               generated seed ISO with CFabric binaries
  netbsd-arm64/
    install.img.gz         NetBSD 10.2 evbarm-aarch64 install image download
    install.img            decompressed working image
    seed.iso               generated seed ISO with CFabric binaries
  openbsd/
    miniroot78.img         OpenBSD 7.8 amd64 ramdisk installer image
    base78.tgz             OpenBSD 7.8 amd64 base sets archive
    libs/ld.so             extracted dynamic loader
    libs/libc.so.102.0     extracted libc
    seed.iso               generated seed ISO with binaries and libs
  openbsd-arm64/
    miniroot78.img         OpenBSD 7.8 arm64 ramdisk installer image
    base78.tgz             OpenBSD 7.8 arm64 base sets archive
    libs/ld.so             extracted dynamic loader
    libs/libc.so.102.0     extracted libc
    seed.iso               generated seed ISO with binaries and libs
  freebsd-riscv64/
    freebsd.qcow2.xz       FreeBSD 14.5 riscv64 cloud image download
    freebsd.qcow2          decompressed working image
    seed.iso               generated seed ISO
  openbsd-riscv64/
    miniroot78.img         OpenBSD 7.8 riscv64 ramdisk installer image
    base78.tgz             OpenBSD 7.8 riscv64 base sets archive
    libs/ld.so             extracted dynamic loader
    libs/libc.so.102.0     extracted libc
    seed-fat.img           generated FAT16/VFAT seed image with binaries and libs
  riscv64-fw/
    u-boot-qemu.deb        cached Debian U-Boot package when no host U-Boot
    uboot.elf              extracted qemu-riscv64_smode U-Boot payload
  dragonfly/
    dfly.img.bz2           DragonFly 6.4.2 live USB image download
    dfly.img               decompressed working image
    seed.iso               generated seed ISO with CFabric binaries
```

The compressed downloads and extracted OpenBSD libraries are retained so
repeat runs are offline-friendly. Decompressed working images are removed
after each successful OS test by default to bound disk usage; set
`CF_BSD_KEEP_IMAGES=1` to keep them for faster local iteration. The generated
seed ISOs and any working images can also be removed with:

```sh
make clean-bsd-vm
```

Delete the whole `build/bsdvm/` directory to force a fresh image download.

## Continuous integration

The nightly workflow runs `make test-bsd-vm` on an Ubuntu runner with QEMU
system emulators (x86-64, AArch64, RV64), AArch64 EDK2 firmware, OpenSBI,
U-Boot `qemu-riscv64_smode` and ISO tooling installed. It caches
`build/bsdvm/` between runs; a cleanup step strips decompressed images,
generated seed images and the cached U-Boot package before the cache is saved,
so the cache holds only the compressed archives, firmware payload and extracted
OpenBSD libraries (a few gigabytes). The suite is nightly-only because booting
nine full BSD images under emulation is too slow for the per-push PR gate.
