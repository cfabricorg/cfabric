# Linux ELF VM Runtime Tests

CFabric's self-contained ELF writers emit Linux executables, multi-TU images,
relocatable objects and shared libraries without an external linker or
assembler. The structural suites (`tests/linker/test_elf_selfcontained.py` and
`tests/linker/test_bsd_elf.py`) validate headers, dynamic tables, notes and
relocations on the host. `tests/linker/test_elf_runtime.py` additionally boots
real Linux kernels under QEMU and runs the generated binaries, checking their
stdout and exit status.

The runtime suite covers:

- single-TU executables and multi-TU `--link` executables,
- native `.o` round trips (`-c` each TU, then `--link a.o b.o`) and a mixed
  `.o` + `.c` link (x86-64, AArch64 and RV64),
- shared libraries (`-shared` and `--link -shared`) loaded with
  `dlopen`/`dlsym`, including a symbol interposed from the main executable,
- an object-linked shared library (x86-64, AArch64 and RV64),
- self-contained TLS (x86-64, AArch64 and RV64): `PT_TLS`,
  `.tdata`/`.tbss` templates, `STT_TLS` symbols, initial-exec TLS GOT slots
  for executables and non-PIC objects (`R_X86_64_TPOFF64`/
  `R_AARCH64_TLS_TPREL64`/`R_RISCV_TLS_TPREL64`), and general-dynamic TLS for
  PIC objects and shared libraries (16-byte GOT `tls_index` pairs with
  `R_X86_64_DTPMOD64`/`R_X86_64_DTPOFF64`, `R_AARCH64_TLS_DTPMOD64`/
  `R_AARCH64_TLS_DTPREL64`, or `R_RISCV_TLS_DTPMOD64`/`R_RISCV_TLS_DTPREL64`
  relocations plus `__tls_get_addr` calls). Tests cover pthread isolation,
  multi-TU/object-linked executables (`-fPIC` objects exercise the
  general-dynamic path), shared libraries loaded both via `dlopen` without
  preload and via `LD_PRELOAD`, host TLS imported by a shared library, and
  GNU `__thread`/block-scope static TLS declarations. Compiler-generated
  TLSDESC objects (Clang x86-64 `-mtls-dialect=gnu2`, Clang AArch64 default,
  and GCC/Clang RV64 `-mtls-dialect=desc`) are linked into shared libraries
  and executables using 16-byte GOT descriptor pairs and `R_*_TLSDESC` dynamic
  relocations; the x86-64 local-static `_TLS_MODULE_BASE_`/DTPOFF32 sequence
  is supported too. Repeated references share one GOT pair per TLS symbol.
  Hosted ELF32 ARMv7/RV32/i386 images emit `PT_TLS` and `STT_TLS` symbols.
  Executables use initial-exec GOT slots (`R_ARM_TLS_TPOFF32`,
  `R_RISCV_TLS_TPREL32` or `R_386_TLS_TPOFF`). Shared libraries use
  general-dynamic TLS with one 8-byte `tls_index` per referenced symbol.
  The loader fills each pair with DTPMOD32 and DTPOFF32 (DTPREL32 on
  RV32) relocations. The library passes its address to `__tls_get_addr`
  (`___tls_get_addr` on i386). QEMU tests on ARMv7 and i386 cover pthread
  isolation, direct `dlopen` and `LD_PRELOAD`. RV32 is checked structurally.
  CFabric `-mtls-dialect=desc` emits TLSDESC code and relocations for
  x86-64, AArch64 and RV64 Linux/BSD ELF images and objects (runtime-tested
  under QEMU Linux). OpenBSD is separate: its `ld.so` lacks dynamic TLS
  relocation support, so its executables use static TP-relative GOT offsets,
  its shared TLS objects are not runtime-preloaded, and TLSDESC objects are
  rejected. The BSD structural suite (`tests/linker/test_bsd_elf.py`)
  checks the same metadata and both relocation models for x86-64, AArch64 and
  RV64; BSD runtime coverage is described in [`bsd-vm.md`](bsd-vm.md).
- global pointer tables, function pointers and string pointers across TUs
  (including `R_RISCV_64`/`R_X86_64_64`/`R_AARCH64_ABS64` relocations),
- `.a` archives of CFabric objects, and (when a cross-capable `clang` and
  `llvm-ar` are installed) compiler-generated Clang `.o` files and archives,
  in both PIC and non-PIC builds. These optional interoperability checks skip
  cleanly if the host `clang` cannot target the architecture.

The Linux writers emit `DT_NEEDED` entries for `libc.so.6`, plus `libm.so.6`
when the imported symbol set contains math functions (`trunc`, `floor`,
`ceil`, `sin`, `pow`, ...). That matters for generated Wren-native executables
(whose runtime validation and `Math` helpers import libm) and for C programs
calling `<math.h>` functions on glibc, where libm is a separate shared object
from libc.

Architectures exercised:

| Architecture | QEMU machine | Kernel / userland |
| --- | --- | --- |
| x86-64 | `pc` | Alpine 3.22 `vmlinuz-virt` + minirootfs |
| AArch64 | `virt` | Alpine 3.22 `vmlinuz-virt` + minirootfs |
| IA-32 | `pc` | Alpine 3.22 `vmlinuz-lts` + minirootfs |
| ARMv7 | `virt` | Alpine 3.22 `vmlinuz-lts` + minirootfs |
| RV64 | `virt` | Debian trixie riscv64 netboot kernel + Alpine 3.22 riscv64 minirootfs |

## Running locally

The suite is opt-in because the first run downloads kernels and rootfs
archives and every image boots a full kernel under emulation:

```sh
make test-elf-vm
```

or directly:

```sh
CF_ELF_VM=1 python3 tests/linker/test_elf_runtime.py
```

Requirements:

- `qemu-system-x86_64`, `qemu-system-aarch64`, `qemu-system-arm` and
  `qemu-system-riscv64` (on Debian/Ubuntu these come from
  `qemu-system-x86`, `qemu-system-arm` and `qemu-system-misc`),
- `cpio`, `gzip`, `tar`,
- network access on the first run to download the kernel and minirootfs
  archives.

The script checks for QEMU and archive tools up front and skips cleanly when
they are unavailable. Network failures during preparation are also reported as
a skip rather than a compiler failure.

## Cache layout

Everything downloaded or extracted lives under `build/elfvm/` (git-ignored):

```
build/elfvm/
  x86_64/
    vmlinuz-virt                 Alpine x86-64 kernel download
    minirootfs-x86_64.tar.gz     Alpine minirootfs archive download
    rootfs/                      extracted rootfs + generated init
    initramfs.cpio.gz            generated initramfs for the current test
  aarch64/
    vmlinuz-virt
    minirootfs-aarch64.tar.gz
    rootfs/
    initramfs.cpio.gz
  x86/
    vmlinuz-lts
    minirootfs-x86.tar.gz
    rootfs/
    initramfs.cpio.gz
  armv7/
    vmlinuz-lts
    minirootfs-armv7.tar.gz
    rootfs/
    initramfs.cpio.gz
  riscv64/
    linux                        Debian riscv64 netboot kernel download
    minirootfs-riscv64.tar.gz    Alpine riscv64 minirootfs download
    rootfs/
    initramfs.cpio.gz
```

The kernels and rootfs archives are retained between runs. The extracted
`rootfs/` trees and generated `initramfs.cpio.gz` files are disposable; remove
them with:

```sh
make clean-elf-vm
```

Delete `build/elfvm/` to force fresh downloads.

## Continuous integration

The nightly workflow runs `make test-elf-vm` on an Ubuntu runner with QEMU,
`cpio`, `gzip` and `tar` installed. It caches `build/elfvm/` between runs; a
cleanup step runs `make clean-elf-vm` before the cache is saved so the cache
contains only the kernel and rootfs archives, not extracted rootfs trees or
generated initramfs files. Like the BSD VM suite, this job is nightly-only
because booting five emulated kernels is too slow for the per-push PR gate.
