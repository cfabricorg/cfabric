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
  src/core/sched.c          # traps, preemptive scheduler, context switch, IPC
  src/core/suite.c          # M0 pure-C checks + M1 kernel tests
  src/arch/<arch>/hal.h     # console, traps, timer, exit HAL per architecture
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

- **M0**: boot, console, pure-C compiler suite, clean shutdown on
  rv64/rv32/arm32/x64; cfpkg orchestration, caching, parallel build and QEMU
  transcript validation.
- **M1 (rv64/rv32; arm32/x64 pending)**: `__attribute__((interrupt))` trap
  entry, machine timer IRQ, preemptive round-robin scheduler, context switch
  and blocking synchronous endpoint IPC. arm32/x64 still run the 25-check M0
  suite until their HALs gain trap/timer support.
- **M2**: user-mode tasks with per-task page tables, syscalls, fault
  isolation across address spaces.

## Current checks

- **M0 (all targets, 25 checks)**: 32-bit arithmetic and signed/unsigned
  division, shifts and bit operations, branches/ternaries/short-circuit
  evaluation, loops, dense and sparse switch statements, recursion, goto,
  static locals, struct copy, little-endian union overlay, 2D arrays,
  function pointers, pointer walking, string literals, 64-bit signed/unsigned
  arithmetic and conversions, width conversions, and f32/f64 arithmetic.
- **M1 (rv64/rv32, 5 checks)**: `trap_recover` (illegal instruction caught,
  PC advanced, execution resumes), `timer_irq` (10 MHz CLINT timer interrupts
  advance a tick counter), `preempt_tasks` (two CPU-bound tasks make progress
  under timer preemption and both complete), `ipc_pingpong` and `ipc_checksum`
  (two tasks rendezvous over a blocking endpoint, 1..20 summed = 210).

## Kernel intrinsics used by the HAL

Compiler-provided (no header needed, callable like the `mmio_*` intrinsics):

| Intrinsic | Meaning |
| :--- | :--- |
| `karch_csr_read(csr)` | read a constant-numbered CSR |
| `karch_csr_write(csr, v)` / `karch_csr_set` / `karch_csr_clear` | CSR write / set bits / clear bits |
| `karch_irq_enable()` / `karch_irq_disable()` | enable/disable maskable interrupts |
| `karch_ctx_switch(&old_sp, new_sp)` | save callee-saved context, switch stacks, resume the new context at its own post-switch point |
| `__attribute__((interrupt))` | function is entered from a hardware trap; compiler emits the full register/CSR frame save, calls the C body with a trap-frame pointer, and returns with `mret` |

RISC-V trap frame (`cf_trap_frame`): `uintptr_t x[32]` (`x[2]` = pre-trap sp),
then `mepc`, `mstatus`, `mcause`, `mtval`. A brand-new task stack is prepared
by writing a 14-word context frame whose first word is a trampoline address
(see `src/core/sched.c`). `karch_*` intrinsics and `__attribute__((interrupt))`
currently support rv32/rv64; other targets reject them at compile time.
