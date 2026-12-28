# Microkernel test OS

`examples/microkernel/` is a small bare-metal microkernel written in C99 and
compiled only through `cfabric --bare-metal`. It boots under QEMU, runs a
deterministic in-kernel compiler test suite, prints a transcript over the UART
and shuts the machine down. It is both a test of the compiler backends and
**the reference example of compiling a multiplatform bare-metal kernel with
`cfpkg kernel microkernel`**.

The example is deliberately structured so a port is just data:
- one C translation unit (`src/kernel.c`) includes the portable core
  (`console`, `ktest`, `sched`, `m2_user`, `suite`) and selects an arch HAL by
  the manifest's `-D` define;
- each `src/arch/<name>/hal.h` provides console output, trap/timer setup,
  exception/trap frames, MMU/paging hooks for user mode and `hal_exit`;
- `microkernel.toml` tells `cfpkg` which `cfabric --bare-metal --arch=...`
  backend to call, which define to pass, how to launch QEMU, the timeout and
  the expected transcript lines;
- `cfpkg` handles parallel compilation, content-addressed caching, QEMU
  invocation and pass/fail validation for every architecture.

## Orchestration: `cfpkg kernel microkernel`

`cfpkg` owns the build and test pipeline, alongside `kernel linux`:

```sh
cfpkg kernel microkernel list  [srcdir]
cfpkg kernel microkernel build [--arch=NAME ...|--all] [--release] [--dry-run] [-jN] [--cfabric PATH] [srcdir]
cfpkg kernel microkernel test  [--arch=NAME ...|--all] [--release] [--dry-run] [-jN] [--timeout=S] [--require-all] [--cfabric PATH] [srcdir]
cfpkg kernel microkernel run   <arch> [--release] [--cfabric PATH] [srcdir]
```

`srcdir` defaults to `examples/microkernel`.

- **build** invokes `cfabric --bare-metal --arch=<cfabric_arch>` once per
  architecture (single translation unit, HAL selected by the manifest's
  `-D` define), in parallel up to `-jN`, into
  `<srcdir>/build/<dev|release>/<arch>/microkernel.elf`. A SHA-256
  fingerprint over the manifest, sources, headers under `include_dirs`,
  cfabric `--version` plus the compiler binary's own hash, flags and profile
  decides freshness; unchanged arches print `[up-to-date]`, and rebuilding
  cfabric invalidates cached images automatically. `--release` selects
  `build/release/` and adds `[build].release_flags`.
- **test** builds stale arches, boots each image with its manifest QEMU
  command (`{image}` replaced by the ELF path), captures the serial
  transcript with a per-arch timeout, and requires every `expect` string,
  no `KTEST FAIL`/`MICROKERNEL FAIL` markers, and QEMU exit status 0. Missing
  QEMU binaries are reported as `[SKIP]` unless `--require-all` is given.
- **run** builds one arch and attaches QEMU to the terminal.
- **list** prints each arch, QEMU availability and image presence.

`make test-microkernel` wraps `cfpkg kernel microkernel test -j4`.

### Using the example as a cfpkg multiplatform workflow

```sh
# Discover targets and QEMU availability
./cfpkg kernel microkernel list

# Compile all five architectures in parallel (dev profile)
./cfpkg kernel microkernel build -j4

# Build a subset or inspect the exact cfabric command without running it
./cfpkg kernel microkernel test --arch=rv64 --arch=arm32 -j2
./cfpkg kernel microkernel build --arch=x64 --dry-run

# Release profile and a single interactive boot
./cfpkg kernel microkernel build --release --all
./cfpkg kernel microkernel run rv64
```

Expected `test` output:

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

Porting to another architecture = add an `[archs.<name>]` entry (backend,
define, QEMU argv, timeout, expect) and a `src/arch/<name>/hal.h`; the core,
tests and cfpkg pipeline stay unchanged.

## Manifest (`examples/microkernel/microkernel.toml`)

```toml
[build]
sources = ["src/kernel.c"]
include_dirs = ["src"]
image = "microkernel.elf"          # optional
# flags = [...]                    # extra cfabric flags (dev)
# release_flags = [...]            # extra cfabric flags (--release)

[archs.rv64]
cfabric_arch = "rv64"              # optional; defaults to the table key
define = "CF_MK_ARCH_RV64"         # optional; defaults to CF_MK_ARCH_<NAME>
qemu = ["qemu-system-riscv64", "-M", "virt", "-bios", "none", "-m", "128M",
        "-nographic", "-kernel", "{image}"]
timeout = 30                       # optional, seconds
expect = ["MICROKERNEL BOOT rv64", "MICROKERNEL PASS 42/42"]
```

Unknown keys are rejected. A new architecture needs an `[archs.<name>]`
entry and a HAL header selected from `src/kernel.c`.

## Targets (M0)

| Arch | Machine / boot | Console | Shutdown |
| :--- | :--- | :--- | :--- |
| `rv64` | QEMU virt, M-mode, `-bios none` | NS16550A @ `0x10000000` | SiFive test finisher |
| `rv32` | QEMU virt, M-mode, `-bios none` | NS16550A @ `0x10000000` | SiFive test finisher |
| `arm32` | QEMU virt cortex-a15, SVC, `-semihosting` | PL011 @ `0x09000000` | ARM semihosting `SYS_EXIT` |
| `x64` | QEMU Multiboot1 long mode, `-no-reboot` | COM1 `0x3F8` | ACPI poweroff |
| `arm64` | QEMU virt cortex-a72, EL1, raw `ARM\x64` Image | PL011 @ `0x09000000` | PSCI `SYSTEM_OFF` |

The kernel prints `MICROKERNEL BOOT <arch>`, one `KTEST PASS <name>` line
per check (`KTEST FAIL <name> got=0x… want=0x…` on mismatch), then
`MICROKERNEL PASS <n>/<total>` (or FAIL) and `MICROKERNEL DONE`.

## Milestone status

All five targets run 42 checks (`MICROKERNEL PASS 42/42`): the 25 M0 compiler
checks, the 5 M1 kernel checks, 3 M2 user-mode/isolation checks, 3 M3
user-IPC/pointer-validation checks, 3 M4 capability/yield/sleep checks and 3
M5 user-heap checks.

| Arch | Timer / IRQ source | Trap entry / return |
| :--- | :--- | :--- |
| `rv64`, `rv32` | CLINT machine timer (5 ms quantum) | `mtvec` -> `__attribute__((interrupt))`, `mret` |
| `x64` | 8259 PIC IRQ0 + PIT (~100 Hz) | IDT gates -> `lidt`/`iretq` wrapper |
| `arm32` | ARM generic timer (CNTP PPI 30) + GIC-400 (~100 Hz) | runtime vector table + `VBAR`, IRQ / undefined wrappers |
| `arm64` | ARM generic timer (CNTP PPI 30) + GICv2 (~1 kHz) | runtime 2 KiB-aligned vector table + `VBAR_EL1`, EL1 IRQ / sync wrappers, `eret` |

## Kernel compiler support

M1 adds two features to the C frontend and all five backends:

- **Trap/context intrinsics**, callable like `mmio_*`:
  `karch_csr_read/write/set/clear(csr[, value])` with a constant CSR number,
  `karch_irq_enable()`, `karch_irq_disable()` and
  `karch_ctx_switch(&old_sp, new_sp)`. The context switch saves
  `ra` and `s0..s11`, stores the stack pointer to `*old_sp`, switches to
  `new_sp`, restores the target context and continues at the target's own
  post-switch point (a brand-new task's frame holds a trampoline PC).
- **`__attribute__((interrupt))`** on a function `void h(struct tf *p)`:
  the emitter wraps the C body with a hardware trap entry, calls the body
  with a trap-frame pointer (then restores the frame and returns with the
  architecture's exception return). Interrupt functions are never inlined
  and never tail-called.
  - RISC-V saves 31 GPRs + `mepc/mstatus/mcause/mtval` (288-byte rv64,
    144-byte rv32) and returns with `mret`.
  - x86-64 saves 15 GPRs beneath the hardware interrupt frame (160 bytes),
    realigns the stack for the C body and returns with `iretq`; `a0` is
    `rdi`.
  - ARM32 `__attribute__((interrupt("irq")))` / `("undef")` switch into SVC
    mode, save r0-r12 plus the banked LR/SPSR and the interrupted `LR_svc`
    in a 64-byte frame; returning restores the banked state and executes
    `subs pc, lr, #4` (IRQ) or `movs pc, lr` (undefined, which skips the
    faulting instruction).
  - ARM64 `__attribute__((interrupt("irq")))` / `("sync")` emit a 272-byte
    frame (`x0..x30`, `SP_EL0`, `ELR_EL1`, `SPSR_EL1`), call the C body with
    the frame pointer in `x0`, restore architectural state and return with
    `eret`. The ARM64 HAL builds a runtime 2 KiB-aligned 16-entry vector table
    in an aligned buffer, loads `VBAR_EL1`, and routes IRQ and EL0 sync
    exceptions through these wrappers. `mk_trap_sync` reads `ESR_EL1`: EC
    `0x15` (SVC from AArch64) dispatches syscalls, other EL0 faults kill the
    task, and EL1 traps (e.g. undefined instruction) advance `ELR_EL1` by 4.

Additional intrinsics: `karch_cp15_read/write` (ARM32 MRC/MCR p15),
`karch_cpsr_read` (ARM32 MRS CPSR), `karch_idt_load`/`karch_lgdt`/`karch_ltr`/
`karch_set_cr3` (x86-64 privileged ops), `karch_a64_sysreg_read/write(enc)`
(ARM64 MRS/MSR with packed 16-bit `op0/op1/CRn/CRm/op2` encoding),
`karch_a64_isb()` and `karch_a64_tlbi_vmalle1()` (ARM64 barriers/TLB flush),
`karch_syscall(nr, arg)` and `karch_enter_user(entry, sp)` (all five
targets).

The scheduler switches contexts both cooperatively and from the timer trap
handler; endpoints implement synchronous blocking IPC (two tasks ping-pong
values 1..20). On ARM32 the vector table is built at runtime in an aligned
buffer and loaded through `VBAR`; trap handlers read GIC IAR/EOIR and rearm
CNTP. On ARM64 the equivalent 2 KiB-aligned vector table is loaded through
`VBAR_EL1` (GICv2 + generic timer, ~1 kHz).

## M2 (all five targets): user mode, page tables and syscalls

`src/core/m2_user.c` builds a fresh page table per user task (Sv39 on rv64, Sv32 on rv32, ARM short descriptors on arm32, 4 KiB-granule 39-bit AArch64 tables on arm64, x86-64 4-level tables) from an
aligned pool (identity-mapped code and stack pages, everything else
unmapped), writes `satp` when the scheduler switches to that task, and enters
U-mode via `karch_enter_user` (clears `mstatus.MPP`, sets `MPIE`/`UXL`,
installs an all-memory NAPOT PMP entry, `mret`). Syscalls are `ecall` from
U-mode: `a3` selects `sys_write` (1) or `sys_exit` (2), `a0` is the argument,
the result returns in `a0`. The trap dispatcher advances `mepc` for ordinary
syscalls; `sys_exit` and exceptions taken with `MPP == U` mark the task dead
and switch to the next ready context on the abandoned stack. Timer IRQs
during U-mode preempt normally, including switching `satp` back and forth.

On arm32, each task gets a 16 KiB-aligned L1 table, a shared-format L2 table
covering the `0x40000000` 1 MiB region with 4 KiB pages (kernel pages
supervisor-only, user code/stack pages APC=full-access), and supervisor
sections for GIC/UART and the boot stack range `0x47f00000`/`0x48000000`.
`karch_syscall` emits `svc #0` (`r3`=nr, `r0`=arg); `karch_enter_user` sets
SP/LR in System mode, programs `SPSR` for USR and exception-returns into user
mode. User faults arrive via the data-abort vector and kill the task.

On x86-64, each task gets fresh PML4/PDPT/PD plus page tables for the first
2 MiB (identity kernel code/data with user code pages marked U=1) and the
4-6 MiB region (data arena with the user stack page U=1), plus huge-page
supervisor mappings for 2-4 MiB and the 6-8 MiB boot stack. A GDT with user
code/data segments (0x23/0x1B) and a 64-bit TSS is loaded via `lgdt`/`ltr`;
the TSS RSP0 is updated on every task switch so ring-3 traps and `int 0x80`
land on the task's kernel stack. `karch_enter_user` builds an `iretq` frame
to ring 3; syscalls use `rax`=nr, `rdx`=arg, result in `rax`. The isolation
test runs UD2 from ring 3 (an unmapped store would require an error-code
trap-frame variant), which the fault gate classifies by CS.RPL and kills.

On arm64, each task gets a root L1 table plus L2/L3 tables: identity blocks
cover GICv2, PL011, the string-pool metadata page, globals/pool and boot stack;
L3 tables cover the kernel code image and globals. User stack/heap pages are
EL0 RW (`AP[1]=1`, UXN/PXN set); the shared user code page clears UXN so EL0 can
execute it (execute permission is controlled by UXN/PXN; user data pages stay
EL0-only). The scheduler switches `TTBR0_EL1` and runs `tlbi vmalle1` per task.
`karch_syscall` emits `svc #0` (`x8`=nr, `x0`=arg, result `x0`; SVC sets ELR
past the instruction so no `elr += 4`); `karch_enter_user` sets
`SP_EL0=usp`, `SPSR_EL1=0` (EL0t), `ELR_EL1=entry` and executes `eret`. User
faults (e.g. an EL0 store to supervisor memory) arrive via the lower-EL sync
vector and kill the task.

Checks (on all targets): `user_syscall`, `user_fault_killed`,
`user_after_fault`.

## M3 (all five targets): user IPC and pointer validation

`m2_user.c` also provides syscalls `3` (`sys_ipc_send(msg*)`) and `4`
(`sys_ipc_recv(msg*)`) over the kernel endpoints from M1. A message is a pair
of machine words (`{endpoint, value}`), copied in from user memory on send and
copied out on receive. Before touching user memory, the syscall handler walks
the current task's page tables (`m2_user_ok`) and verifies that every page in
the range is present, user-accessible, readable for send, and writable for
receive; invalid or supervisor-only pointers return `-1` without faulting the
kernel. Receive blocks the calling task until another task sends, exercising
the scheduler with two concurrent user address spaces.

Checks (on all targets): `user_ipc_sum` (sender and receiver tasks exchange
1..20, receiver sends the sum 210 back), `user_ipc_exits` (both user tasks
exit cleanly), `user_badptr_rejected` (send/recv with a supervisor address
returns `-1` and the task reports success).

## M4 (all five targets): capabilities, yield, sleep and ticks

Each task has a 32-bit endpoint capability mask (`mk_task.cap_mask`, default
`0xF`; tests can restrict a spawned task with `sched_prepare_caps(mask)`).
`sys_ipc_send`/`sys_ipc_recv` treat the message's `ep` field as a handle and
return `-1` when the bit is not set, in addition to the existing pointer and
range checks.

The scheduler gains an `MK_SLEEPING` task state and a per-task `wake_tick`.
On every timer tick, `sched_on_tick()` wakes sleeping tasks whose deadline
has passed (`(int32_t)(g_tick_count - wake_tick) >= 0`, wrap-safe). New
syscalls: `5` = `sys_yield()` (voluntary reschedule, returns 0), `6` =
`sys_sleep(ms)` (blocks until the tick deadline, `MK_TICKS_PER_SEC` ticks:
100 Hz on rv/rv32/arm32/x64, 1 kHz on arm64, minimum one tick), and `7` =
`sys_ticks()` (monotonic tick counter).

Checks (on all targets): `user_caps_enforced` (a task with mask `0x2` is
denied endpoint 0 for send and recv but receives from endpoint 1 via another
task), `user_yield_ok` (`sys_yield()` returns 0 three times and the task
exits), `user_sleep_wake` (a 30 ms sleep blocks for at least 3 ticks and
resumes in user mode). The load cache in the IR optimizer now treats
`OP_SYSCALL` as a memory clobber so values copied out to a user buffer are
reloaded after the syscall.

## M5 (all five targets): multi-page user heaps

Each user task can be given a heap of contiguous 4 KiB pages when its page
table is built (`sched_prepare_heap(base, pages)` plus the builder's
`g_m2_want_heap`). The pages are mapped user-accessible RW on rv64 (Sv39),
rv32 (Sv32), arm32 (short-descriptor L2 AP=11), x64 (4-level PTE U=1) and
arm64 (L3 page AP[1]=1, UXN/PXN), and
allocated from the same per-test aligned page pool as task stacks. Syscalls
`8` = `sys_heap()` and `9` = `sys_heap_pages()` expose the heap base and page
count to user mode. Because heap pages are ordinary validated user mappings,
the existing IPC pointer walker accepts message buffers inside the heap and
rejects pointers outside it.

Checks (on all targets): `user_heap_pages` (a 3-page zeroed heap is written
and read back on all three pages), `user_heap_ipc` (IPC copy-out lands in a
heap page while a pointer one page past the heap returns `-1`),
`user_heap_isolation` (two tasks receive distinct physical heap pages; the
kernel observes both values intact).

## Compiler-checks in the M0 suite

25 checks: 32-bit add/sub, unsigned and signed div/mod, shifts, bit ops,
branches/ternary/short-circuit, counted loops with break/continue, dense and
sparse switch tables, recursion (fib + gcd), goto loops, function-static
locals, struct copy, little-endian union overlay, 2D arrays, function
pointers, pointer walking, string literals, 64-bit unsigned mul/div/shift,
signed 64-bit div/mod, width conversions (i8/u8/i16/u16), and f32/f64
arithmetic. Inputs come from volatile globals so the optimizer cannot fold
the tests away; every target is little-endian.

## Next milestones

- **M1 (done, all targets)** — traps/exceptions, timer interrupts, preemptive
  round-robin scheduling, context switching, synchronous IPC.
- **M2 (done, all targets)** — user-mode tasks, per-task page tables (Sv39,
  Sv32, ARM32 short descriptors, x86-64 4-level), syscall entry and fault
  isolation.
- **M3 (done, all targets)** — user IPC syscalls with copy-in/copy-out and
  user-pointer validation.
- **M4 (done, all five targets)** — per-task endpoint capabilities, cooperative
  yield, timer sleep and tick clock.
- **M5 (done, all five targets)** — multi-page per-task user heaps with
  `sys_heap()` / `sys_heap_pages()` and heap-based IPC validation.
- **M6 (ideas)** — endpoint creation/transfer between tasks, timer timeouts on
  IPC, heap growth (`sys_brk`), and a small in-kernel shell or test launcher.
