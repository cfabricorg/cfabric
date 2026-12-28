# CFabric bare-metal microkernel (test OS)

A tiny freestanding microkernel used as an end-to-end compiler test: it is
written in C99, compiled solely by `cfabric --bare-metal`, and booted under
QEMU on four architectures. It reports a deterministic transcript over the
UART and powers the machine off.

```
examples/microkernel/
  microkernel.toml          # cfpkg build/test manifest
  src/kernel.c              # single translation unit (selects the arch HAL)
  src/core/console.c        # portable formatting over hal_putc()
  src/core/ktest.c          # KTEST PASS/FAIL runner and summary
  src/core/suite.c          # milestone 0 pure-C compiler checks (25 checks)
  src/arch/<arch>/hal.h     # console + exit HAL per architecture
```

Targets: `rv64` and `rv32` (QEMU virt, M-mode, NS16550A UART), `arm32` (QEMU
virt cortex-a15, PL011 UART, semihosting), `x64` (Multiboot1 long mode, COM1).
Missing QEMU binaries are skipped.

## Build and test

Driven by the `cfpkg kernel microkernel` target (see `docs/microkernel.md`):

```sh
./cfpkg kernel microkernel list
./cfpkg kernel microkernel build -j4
./cfpkg kernel microkernel test -j4
./cfpkg kernel microkernel build --arch=rv64 --dry-run
./cfpkg kernel microkernel run rv64
```

or from the repository root: `make test-microkernel`.

Images and fingerprints land in `examples/microkernel/build/<profile>/<arch>/`
(gitignored). The fingerprint hashes the manifest, all files under
`include_dirs` plus each listed source, the cfabric version, and the arch
flags — so unchanged arches are skipped, and a source edit rebuilds only the
affected targets on the next build.

## Manifest

`microkernel.toml` is read by cfpkg:

- `[build]`: `sources` (required), `include_dirs`, `flags`, `release_flags`,
  `image` (default `microkernel.elf`).
- `[archs.<name>]`: `cfabric_arch` (default: the table key), `define` (default
  `CF_MK_ARCH_<NAME>`), `qemu` (argv with `{image}` substituted), `timeout`
  (seconds, default 30), `expect` (transcript substrings required on success).

To add a target, add an `[archs.<name>]` table and a matching HAL under
`src/arch/<name>/hal.h` selected from `src/kernel.c`.

## Milestones

- **M0 (current)**: boot, console, pure-C compiler suite, clean shutdown on
  rv64/rv32/arm32/x64; cfpkg orchestration, caching, parallel build and QEMU
  transcript validation.
- **M1**: traps/exceptions, timer IRQ, preemptive scheduler, context switch,
  synchronous IPC (needs `cfabric/kernel.h` intrinsics and
  `__attribute__((interrupt))`).
- **M2**: user-mode tasks with per-task page tables, syscalls, fault
  isolation across address spaces.

## Current checks (M0)

25 `KTEST` checks covering 32-bit arithmetic and signed/unsigned division,
shifts and bit operations, branches/ternaries/short-circuit evaluation,
loops, dense and sparse switch statements, recursion, goto, static locals,
struct copy, little-endian union overlay, 2D arrays, function pointers,
pointer walking, string literals, 64-bit signed/unsigned arithmetic and
conversions, width conversions, and f32/f64 arithmetic.
