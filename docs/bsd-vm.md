# BSD VM Runtime Tests

CFabric's self-contained ELF writers emit executables, multi-TU images and
shared libraries for FreeBSD, NetBSD, OpenBSD and DragonFly. The structural
tests (`tests/linker/test_bsd_elf.py`) check their ELF headers, notes, dynamic
tables and entry symbols on the host. `tests/linker/test_bsd_vm.py` goes
further and boots each image on a real BSD system under QEMU, then runs:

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
- initial-exec TLS executables, object-linked/multi-TU TLS, and (on FreeBSD,
  NetBSD and DragonFly) a multi-TU shared TLS library preloaded at startup
  (`LD_PRELOAD`), exercising `PT_TLS`, `.tdata`/`.tbss`, `STT_TLS` symbols and
  TLS GOT slots. FreeBSD/NetBSD/DragonFly use dynamic TPOFF/TPREL relocations;
  OpenBSD executables resolve TP-relative GOT slots to static offsets at link
  time because OpenBSD's `ld.so` rejects TLS dynamic relocations. OpenBSD
  shared TLS libraries are built and structurally checked, but not preloaded
  in the VM test because its loader cannot relocate them.

Coverage:

| Architecture | FreeBSD | NetBSD | OpenBSD | DragonFly |
| --- | :---: | :---: | :---: | :---: |
| x86-64 | yes | yes | yes | yes |
| AArch64 | yes | yes | yes | n/a (x86-64 only) |

`tests/linker/test_bsd_elf.py` also checks RV64 BSD TLS metadata and
relocations (including static TP offsets for OpenBSD executables); there is no
RV64 BSD VM profile in the current QEMU suite.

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
```

Requirements:

- `qemu-system-x86_64` for the x86-64 images.
- `qemu-system-aarch64` plus EDK2 AArch64 firmware for the AArch64 images
  (on macOS via Homebrew QEMU: `/opt/homebrew/share/qemu/edk2-aarch64-code.fd`;
  on Debian/Ubuntu the `qemu-efi-aarch64` package, or set
  `CF_AARCH64_BIOS=/path/to/firmware.fd`).
- An ISO creation tool: `hdiutil` on macOS, or `genisoimage`/`mkisofs`/`xorriso`
  on other hosts.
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

The nightly workflow runs `make test-bsd-vm` on an Ubuntu runner with both QEMU
system emulators, AArch64 EDK2 firmware and ISO tooling installed. It caches
`build/bsdvm/` between runs; a cleanup step strips decompressed images and
generated seed ISOs before the cache is saved, so the cache holds only the
compressed archives and extracted OpenBSD libraries (a few gigabytes). The
suite is nightly-only because booting seven full BSD images under emulation is
too slow for the per-push PR gate.
