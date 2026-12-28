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
  src/core/m2_user.c        # rv64: Sv39 user tasks, ecall syscalls, faults
  src/core/suite.c          # M0 pure-C checks + M1/M2 kernel tests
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
- **M1 (all four targets)**: `__attribute__((interrupt))` trap entry, timer
  IRQ, preemptive round-robin scheduler, context switch and blocking
  synchronous endpoint IPC.
- **M2 (all four targets)**: user-mode tasks with per-task page tables
  (Sv39 / Sv32 / ARM short descriptors / x86-64 4-level), syscalls (`ecall`
  on RISC-V, `svc` on ARM32, `int 0x80` on x86-64; `sys_write`, `sys_exit`),
  timer preemption while in user mode and fault isolation (a faulting user
  task is killed while the kernel and later tasks continue).
- **M3 (all four targets)**: user-pointer validation in syscalls and blocking
  user-to-user IPC through kernel endpoints (`sys_ipc_send`, `sys_ipc_recv`)
  with copy-in/copy-out of small messages and concurrent user tasks.
- **M4 (all four targets)**: per-task endpoint capability masks, cooperative
  `sys_yield()`, timer-driven `sys_sleep(ms)` with scheduler wakeups, and a
  monotonic tick clock (`sys_ticks()`).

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
| `karch_syscall(nr, arg)` | rv32/rv64: `a3=nr, a0=arg; ecall`; arm32: `r3=nr, r0=arg; svc #0`; x64: `rax=nr, rdx=arg; int 0x80`; returns in `a0`/`r0`/`rax` |
| `karch_enter_user(entry, sp)` | rv32/rv64: clear MPP, set MPIE (+UXL on rv64), enable PMP, `mret`; arm32: System-mode SP/LR setup, `SPSR=USR`, exception return; x64: `iretq` to ring 3 (SS 0x1B, CS 0x23) |
| `karch_syscall(nr, arg)` syscalls | `1` = `sys_write(byte)` (returns 0), `2` = `sys_exit(code)`, `3` = `sys_ipc_send(msg*)` (`{ep, val}` copied in, capability-checked, returns 0 or -1), `4` = `sys_ipc_recv(msg*)` (`{ep}` in, `val` copied out, capability-checked, returns 0 or -1), `5` = `sys_yield()`, `6` = `sys_sleep(ms)`, `7` = `sys_ticks()` (100 Hz tick counter) |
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

A brand-new task stack is prepared by writing a small context frame whose
first word is a trampoline address (14 words on rv/x64, 10 words on arm32; see
`src/core/sched.c`).
