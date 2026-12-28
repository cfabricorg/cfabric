# CFabric bare-metal microkernel (test OS)

A tiny freestanding microkernel used as an end-to-end compiler test **and as
the reference example of compiling a multiplatform kernel with `cfpkg`**:
one C99 translation unit is compiled by `cfabric --bare-metal` for five
architectures (`rv64`, `rv32`, `arm32`, `x64`, `arm64`), booted under QEMU, checked
against a deterministic transcript, and shut down cleanly.

`cfpkg kernel microkernel` reads `microkernel.toml`, builds each architecture
in parallel with a content-addressed cache, and boots every image in QEMU to
validate the expected output. The kernel itself is only one source file plus
one HAL header per architecture — everything else is handled by the
compiler and `cfpkg`.

```
examples/microkernel/
  microkernel.toml          # cfpkg build/test manifest
  src/kernel.c              # single translation unit (selects the arch HAL)
  src/core/console.c        # portable formatting over hal_putc()
  src/core/ktest.c          # KTEST PASS/FAIL runner and summary
  src/core/sched.c          # traps, preemptive scheduler, context switch, IPC
  src/core/m2_user.c        # user mode/page tables (all arches), syscalls, heaps, faults
  src/core/suite.c          # M0 pure-C checks + M1/M2/M3/M4/M5 kernel tests
  src/arch/<arch>/hal.h     # console, traps, timer, MMU, exit HAL per architecture
```

Targets: `rv64` and `rv32` (QEMU virt, M-mode, NS16550A UART), `arm32` (QEMU
virt cortex-a15, PL011 UART, semihosting), `x64` (Multiboot1 long mode, COM1),
and `arm64` (QEMU virt cortex-a72, EL1, raw `ARM\x64` Image, PL011 UART, PSCI
shutdown). Missing QEMU binaries are skipped.

## Build and test with cfpkg

This is the intended way to use the example: let `cfpkg kernel microkernel`
drive `cfabric`, QEMU, caching and pass/fail validation. See
`docs/microkernel.md` for the full reference.

```sh
./cfpkg kernel microkernel list                 # arches, QEMU availability, images
./cfpkg kernel microkernel build -j4            # compile all arches in parallel
./cfpkg kernel microkernel build --arch=rv64 --dry-run
./cfpkg kernel microkernel build --release --all
./cfpkg kernel microkernel test -j4             # build + boot + transcript check
./cfpkg kernel microkernel test --arch=rv64 --arch=arm32 -j2
./cfpkg kernel microkernel run rv64             # build one arch and attach QEMU
```

From the repository root, `make test-microkernel` runs the full matrix with
`-j4`.

A successful test run looks like:

```
cfpkg kernel microkernel: [build] rv64
cfpkg kernel microkernel: [build] rv32
cfpkg kernel microkernel: [build] arm32
cfpkg kernel microkernel: [build] x64
cfpkg kernel microkernel: [build] arm64
cfpkg kernel microkernel: [PASS] rv64: 42 checks
cfpkg kernel microkernel: [PASS] rv32: 42 checks
cfpkg kernel microkernel: [PASS] arm32: 42 checks
cfpkg kernel microkernel: [PASS] x64: 42 checks
cfpkg kernel microkernel: [PASS] arm64: 42 checks
cfpkg kernel microkernel: 5 passed, 0 failed, 0 skipped
```

Images and fingerprints land in `examples/microkernel/build/<dev|release>/<arch>/`
(gitignored). The SHA-256 fingerprint covers the manifest, each listed source
and every file under `include_dirs`, the `cfabric` version *and the compiler
binary's own hash*, build flags and profile — so unchanged arches print
`[up-to-date]`, editing a source rebuilds only affected targets, and
rebuilding `cfabric` invalidates cached kernel images automatically.

## Manifest

`microkernel.toml` is read by cfpkg:

- `[build]`: `sources` (required; this example is a single translation unit
  `src/kernel.c`), `include_dirs`, `flags`, `release_flags`, `image`
  (default `microkernel.elf`).
- `[archs.<name>]`: `cfabric_arch` (default: the table key), `define` (default
  `CF_MK_ARCH_<NAME>`), `qemu` (argv with `{image}` substituted), `timeout`
  (seconds, default 30), `expect` (transcript substrings required on success).

To add a target, add an `[archs.<name>]` table and a matching HAL under
`src/arch/<name>/hal.h` selected from `src/kernel.c`. `cfabric` needs a
`--bare-metal --arch=<cfabric_arch>` backend, and the kernel only needs the
HAL surface (console, trap/timer entry, MMU/paging hooks for user mode,
`hal_exit`). No other project files need to change.

## Milestones

- **M0**: boot, console, pure-C compiler suite, clean shutdown on
  rv64/rv32/arm32/x64/arm64; cfpkg orchestration, caching, parallel build and
  QEMU transcript validation.
- **M1 (all five targets)**: `__attribute__((interrupt))` trap entry, timer
  IRQ, preemptive round-robin scheduler, context switch and blocking
  synchronous endpoint IPC.
- **M2 (all five targets)**: user-mode tasks with per-task page tables
  (Sv39 / Sv32 / ARM short descriptors / x86-64 4-level / AArch64 39-bit
  4 KiB), syscalls (`ecall` on RISC-V, `svc` on ARM32/ARM64, `int 0x80` on
  x86-64; `sys_write`, `sys_exit`),
  timer preemption while in user mode and fault isolation (a faulting user
  task is killed while the kernel and later tasks continue).
- **M3 (all five targets)**: user-pointer validation in syscalls and blocking
  user-to-user IPC through kernel endpoints (`sys_ipc_send`, `sys_ipc_recv`)
  with copy-in/copy-out of small messages and concurrent user tasks.
- **M4 (all five targets)**: per-task endpoint capability masks, cooperative
  `sys_yield()`, timer-driven `sys_sleep(ms)` with scheduler wakeups, and a
  monotonic tick clock (`sys_ticks()`).
- **M5 (all five targets)**: multi-page per-task user heaps (`sys_heap()`,
  `sys_heap_pages()`), mapped as user RW pages in each task's page table and
  usable with the existing validated IPC copy-in/copy-out.

## Current checks

- **M0 (all targets, 25 checks)**: 32-bit arithmetic and signed/unsigned
  division, shifts and bit operations, branches/ternaries/short-circuit
  evaluation, loops, dense and sparse switch statements, recursion, goto,
  static locals, struct copy, little-endian union overlay, 2D arrays,
  function pointers, pointer walking, string literals, 64-bit signed/unsigned
  arithmetic and conversions, width conversions, and f32/f64 arithmetic.
- **M2 (all targets, 3 checks)**: `user_syscall` (U-mode task makes ecall
  syscalls and exits cleanly while timer preemptions occur), `user_fault_killed`
  (store to an unmapped user address traps; task killed, kernel survives),
  `user_after_fault` (a fresh user task with its own page table runs after the
  fault).
- **M3 (all targets, 3 checks)**: `user_ipc_sum` (two concurrent U-mode tasks
  exchange 20 messages through a kernel endpoint and the receiver returns the
  sum 210), `user_ipc_exits` (both user tasks exit cleanly), and
  `user_badptr_rejected` (syscalls reject non-user/unmapped message pointers
  with `-1` instead of faulting the kernel).
- **M4 (all targets, 3 checks)**: `user_caps_enforced` (restricted task's
  capability mask denies endpoint 0 while allowing endpoint 1, receiving a
  message from another task), `user_yield_ok` (`sys_yield()` returns cleanly),
  and `user_sleep_wake` (task sleeps 30 ms until timer ticks elapse and
  resumes in user mode).
- **M5 (all targets, 3 checks)**: `user_heap_pages` (3-page zeroed heap is
  writable/readable across pages), `user_heap_ipc` (IPC copy-out into a heap
  page succeeds while a pointer one page past the heap is rejected),
  `user_heap_isolation` (two tasks have distinct physical heap pages).
- **M1 (all targets, 5 checks)**: `trap_recover` (illegal instruction caught,
  PC advanced, execution resumes), `timer_irq` (CLINT / PIT / generic-timer
  interrupts advance a tick counter), `preempt_tasks` (two CPU-bound tasks
  make progress under timer preemption and both complete), `ipc_pingpong` and
  `ipc_sends` (two tasks rendezvous over a blocking endpoint, 1..20 summed =
  210).

## Kernel intrinsics used by the HAL

Compiler-provided (no header needed, callable like the `mmio_*` intrinsics):

| Intrinsic | Meaning |
| :--- | :--- |
| `karch_csr_read(csr)` | RISC-V: read a constant-numbered CSR |
| `karch_csr_write(csr, v)` / `karch_csr_set` / `karch_csr_clear` | RISC-V: CSR write / set bits / clear bits |
| `karch_cp15_read(enc)` / `karch_cp15_write(enc, v)` | ARM32: MRC/MCR p15 (`enc = crn<<8\|crm<<4\|opc2`) |
| `karch_cpsr_read()` | ARM32: MRS CPSR (used for IRQ save/restore) |
| `karch_idt_load(desc)` | x86-64: `lidt` a 10-byte IDT descriptor |
| `karch_a64_sysreg_read(enc)` / `karch_a64_sysreg_write(enc, v)` | ARM64: MRS/MSR using packed `op0<<14\|op1<<11\|CRn<<7\|CRm<<3\|op2` encoding |
| `karch_a64_isb()` / `karch_a64_tlbi_vmalle1()` | ARM64: instruction barrier / full stage-1 TLB invalidate (`dsb ish; tlbi vmalle1; dsb ish; isb`) |
| `karch_syscall(nr, arg)` | rv32/rv64: `a3=nr, a0=arg; ecall`; arm32: `r3=nr, r0=arg; svc #0`; x64: `rax=nr, rdx=arg; int 0x80`; arm64: `x8=nr, x0=arg; svc #0`; returns in `a0`/`r0`/`rax`/`x0` |
| `karch_enter_user(entry, sp)` | rv32/rv64: clear MPP, set MPIE (+UXL on rv64), enable PMP, `mret`; arm32: System-mode SP/LR setup, `SPSR=USR`, exception return; x64: `iretq` to ring 3 (SS 0x1B, CS 0x23); arm64: `SP_EL0=sp`, `SPSR_EL1=EL0t`, `ELR_EL1=entry`, `eret` |
| `karch_syscall(nr, arg)` syscalls | `1` = `sys_write(byte)` (returns 0), `2` = `sys_exit(code)`, `3` = `sys_ipc_send(msg*)` (`{ep, val}` copied in, capability-checked, returns 0 or -1), `4` = `sys_ipc_recv(msg*)` (`{ep}` in, `val` copied out, capability-checked, returns 0 or -1), `5` = `sys_yield()`, `6` = `sys_sleep(ms)`, `7` = `sys_ticks()` (100 Hz tick counter; 1 kHz on arm64), `8` = `sys_heap()` (base of task heap), `9` = `sys_heap_pages()` |
| `karch_lgdt(desc)` / `karch_ltr(sel)` / `karch_set_cr3(root)` | x86-64 GDT load, task register load (TSS selector 0x28), CR3 switch |
| `karch_irq_enable()` / `karch_irq_disable()` | enable/disable maskable interrupts on every target |
| `karch_ctx_switch(&old_sp, new_sp)` | save callee-saved context, switch stacks, resume the new context at its own post-switch point |
| `__attribute__((interrupt))` | trap entry wrapper: full register frame, C body receives a trap-frame pointer, exception return (`mret` / `iretq` / ARM `subs pc,lr,#4` or `movs pc,lr`) |

Trap frames (`cf_trap_frame`):
- **rv64/rv32**: `uintptr_t x[32]` (`x[2]` = pre-trap sp), then `mepc`,
  `mstatus`, `mcause`, `mtval` (288 / 144 bytes).
- **x64**: `uint64_t r[15]` (rax,rbx,rcx,rdx,rsi,rdi,rbp,r8..r15), `rip`,
  `cs`, `rflags`, `rsp`, `ss` (160 bytes).
- **arm32**: `uint32_t r[13]` (r0..r12); the wrapper also keeps the banked
  exception-mode LR/SPSR and the interrupted SVC LR in its 64-byte frame so
  handlers survive preemption across context switches.
  `__attribute__((interrupt("irq")))` and `__attribute__((interrupt("undef")))`
  select the ARM exception mode/return sequence.
- **arm64**: `uint64_t x[31]` (x0..x30), `sp_el0`, `elr`, `spsr` (272
  bytes). `__attribute__((interrupt("irq")))` / `("sync")` select the IRQ or
  lower-EL synchronous wrapper (both return with `eret`).

A brand-new task stack is prepared by writing a small context frame whose
first word is a trampoline address (14 words on rv/x64/arm64, 10 words on
arm32; see `src/core/sched.c`).
