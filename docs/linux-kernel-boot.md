# Booting a CFabric-compiled x86-64 Linux kernel

Status as of the December 2026 session: a purely CFabric-compiled
`allnoconfig` x86-64 bzImage (hybrid build, see below) boots all the way
to `VFS: Unable to mount root fs` (the expected endpoint without an
initrd) with a CFabric banner. With an initramfs, `/init` execs, prints
its marker to the serial console and powers off — the boot milestone
is met (see below for the last bug that blocked it).

This document records how to build and boot, the bugs found and fixed
along the way, and the debugging techniques that worked.

## Build and boot

```sh
make -j32 cfabric
make -C /tmp/opencode/linux-6.12 clean
make -C /tmp/opencode/linux-6.12 ARCH=x86_64 \
    CC=/tmp/opencode/cf-kcc.sh HOSTCC=gcc -j32 bzImage
timeout 20 qemu-system-x86_64 \
    -kernel /tmp/opencode/linux-6.12/arch/x86/boot/bzImage \
    -m 512 -nographic -serial file:/tmp/boot.log -monitor none \
    -append "earlyprintk=serial,ttyS0 console=ttyS0 panic=-1" -no-reboot
```

* `cf-kcc.sh` delegates `.S` files, `-m16`, `-E`, `-S`, `-fPIE`/`-fpie`
  to GCC; everything else goes to CFabric. One `CC=` per build: changing
  `CC=` between builds invalidates every `.cmd` file and silently
  rebuilds with the other compiler — early "boot success" claims in this
  project were exactly that trap. Always `make clean` first when
  switching, and check the boot banner says CFabric.
* `timeout 20` is a watchdog, not a delay: with `panic=-1` QEMU exits by
  itself in a few seconds. With `panic=0` the kernel hangs forever in
  the panic loop, so QEMU sits until the timeout — only use `panic=0`
  when you want a halted guest for a QMP RAM dump.
* A full clean build takes ~11 s wall at `-j32` (~120 s user). CFabric
  dominates; external tools (as/ld/objcopy/gzip) are a few percent.

## Bugs found and fixed

* **PC32 relocs missing the −4 addend** for asm branches/calls to
  external symbols (`call __sw_hweight64` landed 4 bytes into the
  callee). Fixed at the pendref and RIP-relative creation sites.
* **`_Generic` speculative evaluation left stale wire-cache entries**:
  the controlling expression was synthesized, nodes rewound, but
  `s_var_wire[]` still pointed at the discarded node id, which the next
  emitted node reused — `slab_folio(slab)` folded to `NULL` inside
  `__folio_set_slab`. Now rolled back fully (nodes, consts, labels,
  locals, storage, var cache), like the existing `sizeof` helper.
* **`__aligned(N)` truncated through `uint8_t`**:
  `__aligned(256)` became 0, so `struct pool_workqueue` got size 288
  instead of 512 alignment-rounded bytes and `BUG_ON(pwq & 0xff)` fired.
* **`call %c[func]` encoded register-indirect**: the address was staged
  in RAX and clobbered by an earlier call in the same template
  (`run_on_irqstack`: `call irq_enter_rcu` before `call %c[__func]`).
  Symbolic `%c` operands now emit a direct call (label reloc).
* **Symbolic `"m"` operands staged into a register**: correct in place,
  wrong inside `.altinstr_replacement` copies. Object output now encodes
  them RIP-relative by name (input and output), resolved through
  `cf_global_at_offset` so tentative/replacement globals bind to their
  definition. Gated to object mode because the JIT resolves those
  relocs incorrectly.
* **Matching-constraint (`"0"`) memory operands forced to register form**
  in the tie pass; they now keep the tied operand's memory form.
* **Writer `chunk_base` for plain `.text` chunks** used the
  core-relative delta instead of the absolute `.text` offset, so
  `.altinstructions` entries pointed into an unrelated function.
* **Duplicate asm-label symbols from speculative chunks**: the writer
  emitted label symbols for chunks that were never emitted, and
  by-name relocs bound to the bogus `.text` copy (`int3_selftest_ip`
  selftest failed). Unemitted chunks are now skipped.
* **`.skip` pad insertion didn't shift labels at exactly `insert_off`**,
  so `alt_total_slen` computed 0, `instrlen=0` made
  `apply_relocation()` skip all rel32 fixups in copied replacements.
  Occurrence shifting is now sequence-aware.
* **`movabs` to r8–r15 used REX.R instead of REX.B** in
  `x_object_abs64` (opcode-embedded register), so absolute symbol
  materializations landed in the low register (`%rcx` for `%r9`).
* **`__cleanup__` attributes were parsed and dropped**: every
  `guard(mutex)` lock was never released (kernel deadlocked on
  `ioapic_mutex`). Cleanup calls now run at block fallthrough and on
  every return path. Break/continue/goto out of a guarded block are
  not yet handled.
* **Stack-slot reuse**: `local_mem_bytes` was a monotonic bump cursor,
  so frames ballooned across scopes and synth-inlined calls
  (`__rmqueue_pcplist`: 0xb08 vs GCC's 0x50) and eventually overflowed
  16 KiB thread stacks into neighbouring stacks. Scope/inline exit now
  restores a separate cursor (`local_mem_cursor`) and truncates the
  recorded local-object extents, while `local_mem_bytes` keeps the
  high-water mark for frame sizing.
* **PnR slot-overlap checks** added to the remaining wire-assignment
  paths (two-operand tying, Belady eviction, FP-pair allocation).

Bugs found in the follow-up session (boot now reaches the VFS panic):

* **`CONST - 0` folded to 0**: the synth identity fold for `OP_SUB`
  returned the RHS wire when the LHS was also constant, so
  `THREAD_SIZE - TOP_OF_KERNEL_STACK_PADDING` lost `THREAD_SIZE` in
  `task_pt_regs()` and every thread stack was computed one allocation
  (16 KiB) low — PID1's stack landed on a live SLUB page, and a
  `memset` there zeroed its own return address. Fixed in
  `c_synth_expr.inc` (the optimizer's version was already guarded by
  `k0 != k1`).
* **64-bit `"i"` immediates truncated to imm32 in inline asm**: the
  assembler emitted `mov imm32` (C7) for `mov $imm64, %reg` instead of
  `movabs`, breaking the `runtime_const_ptr` placeholder layout whose
  fixup offsets assume a 10-byte movabs — the runtime fixup then wrote
  the `d_hash` base 4 bytes into the instruction and corrupted
  `__d_lookup`. Fixed in `src/frontend/assembly.c` (movabs when the
  value does not fit imm32; range checks elsewhere now fail loudly
  instead of silently truncating).
* **`__cleanup__` on for-init variables never ran on loop fallthrough
  exit**: `scoped_guard` is a for-loop scope; cf emitted the destructor
  only on return paths, leaking `fwnode_link_lock` in
  `device_links_check_suppliers` and deadlocking the second probe.
  Fixed by emitting cleanups at every for-loop exit path in
  `c_synth_stmt.inc`.
* **Assembler audit vs the GAS testsuite** (`x86_64.s`, `movz.s`,
  `movs.s`, `lea64.s`, `sib.s`, `movx64.s` — all clean where cf claims
  support): string-op matcher was eating `movsx` as `movsw` (any
  trailing char counted as a size suffix); plain `movzx/movsx/movsxd`
  forms unsupported; the frontend overrode literal-register sizes with
  the mnemonic suffix size (breaking `movsxb ..., %dx` dest width);
  `cmovb` hardcoded 32-bit; missing `0x67` address-size prefix for
  32-bit addressing in 64-bit mode; baseless SIB forms `(,idx,scale)`
  and scale expressions unsupported; moffs accumulator forms now match
  GAS's choice rule. Details in the commit message.

Regression coverage lives in `tests/core/test_correctness_fixes.py`
(255 checks), including object-level checks for the `%c[func]` direct
call, symbolic `"m"` RIP-relative encoding, `_Generic` after a branch,
`__aligned(256)` sizing, `__cleanup__` exit paths, `CONST - 0` folds,
for-loop cleanup fallthrough, the branching-ternary common-type rule,
transparent-union parameters, and the asm encodings above.

## Debugging techniques that worked

* **QEMU `-d int` trace**: exact faulting RIP/registers for the first
  exception, without guest cooperation.
* **GDB stub via a small Python remote-protocol client**: hardware
  breakpoints and watchpoints (batch GDB fought back; the raw protocol
  is simple). Breakpoints near the fault only — with a DR breakpoint
  active the guest runs ~100× slower. Watchpoints on a return-address
  slot identified the exact corrupting store.
* **Runtime text diff**: `pmemsave` the guest text at the hang and diff
  against the vmlinux file image — shows precisely what alternative
  patching wrote, and where.
* **Object-vs-GCC disassembly** using the saved command in
  `<dir>/.<obj>.cmd` with the shim replaced by `gcc`.
* **Netlist dumps** (`--netlist`) to inspect IR wires, registers and
  slot assignments for a single TU.

## Open issues

* (Fixed) `/init` died during exec teardown before issuing any write:
  the serial log ended with a `bad pmd` warning (or a silent triple
  fault, depending on the run) and QEMU exited. Root cause, found by
  dumping the IDT at `Run /init`: most exception gates still pointed at
  `early_idt_handler_array` — `trap_init` had never run its
  `idt_setup_traps` half. `init/main.c` defines
  `void __init __weak trap_init(void) { }` as a fallback for other
  architectures, and CF's empty-body call elimination (a call whose
  callee body is `{}` is dropped as a no-op) folded the
  `start_kernel -> trap_init()` call away in that TU, so the real
  `trap_init` in `arch/x86/kernel/traps.c` never executed. Any
  `#UD`/`#GP`/#DF during exec fault handling then dispatched into
  `__INIT` text that had been marked NX (or recursed through the early
  handler), producing the varying `bad pmd` / NX-fetch / double-fault
  symptoms. Fix: weak definitions are only fallbacks — empty-body
  elimination, synth inlining, and the optimizer's pure-call
  effect/equivalence reasoning now all skip preemptible (weak in
  hosted-object mode) callees, leaving a symbolic call the linker can
  bind to the strong definition. (`console_on_rootfs()` itself already
  succeeded after the `COUNT_ARGS` fix below made `console_setup`
  copy `"ttyS"` into its buffer, so the 8250 console matched.)
* (Fixed) `COUNT_ARGS()` with an empty pack returned 1: the preprocessor
  collected a phantom empty argument for `()` invocations of pure-pack
  macros, so the pack never looked empty, the `, ##X` comma was never
  elided, and every 2-arg `strscpy()` in the kernel expanded to the
  3-arg form with size 0 (`console_setup` copied nothing, the 8250
  console never matched `console=ttyS0`, and `/dev/console` open failed
  `-ENODEV` via `console_device()` returning NULL on an empty match).
* Two further cf bugs fixed on the way to a working exec: the branching
  ternary coerced the false arm to the true arm's type (truncating
  `DEFAULT_MAP_WINDOW` in `TASK_SIZE_LOW` to 0xfffff000, which sent the
  exec stack to a bogus address and failed with `-EFAULT`), and
  `__transparent_union__` was ignored entirely (callee dereferenced the
  by-value `release_pages_arg` as if passed by reference, corrupting
  page-array indexing in `release_pages`).
* Several initcalls return with interrupts disabled (the
  `do_one_initcall` WARNING) — the `irqs_disabled()` checks via
  pushf/popf inline asm are suspect, but boots proceed regardless.
* `__cleanup__` on break/continue/goto exits is not yet emitted
  (for-init variables at loop fallthrough and return paths are).
* Plain `%[op]` (no `%c`) symbolic `"i"` operands in replacement
  sections still stage into a register; no kernel site appears to rely
  on it, but it is the same flaw class as the fixed `%c` case.
* Frames are still much larger than GCC's; stack-usage headroom on
  16 KiB thread stacks is thin in deep copy/alloc paths.

## Licensing note

The binutils/GAS testsuite
(`gas/testsuite/gas/i386/x86_64.s/.d` etc.) was consulted as a
behavioral reference for encodings (e.g. `movabs` to `%r8` is
`49 b8 …`). Binutils is GPL and CFabric is MIT: no test files or code
were copied into this tree — only ISA encoding facts, with our own
regression tests written from them.
