# Booting a CFabric-compiled x86-64 Linux kernel

Status as of the December 2026 session: a purely CFabric-compiled
`allnoconfig` x86-64 bzImage (hybrid build, see below) boots through
decompression, `setup_arch`, memblock/SLUB init, scheduler and kthreadd
startup, and into PID 1's initcalls. It currently dies there calling a
NULL initcall pointer right after `init_hw_perf_events` (which also
returns with interrupts disabled — an open bug, see below). The GCC
oracle build of the same config reaches the VFS panic.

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

Regression coverage lives in `tests/core/test_correctness_fixes.py`
(247 checks), including object-level checks for the `%c[func]` direct
call, symbolic `"m"` RIP-relative encoding, `_Generic` after a branch,
`__aligned(256)` sizing, and `__cleanup__` exit paths.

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

* Boot dies in PID 1 after `init_hw_perf_events` (which itself returns
  with interrupts disabled): the next initcall pointer passed to
  `do_one_initcall` is NULL. `initcall_levels[]` contents are correct
  in both builds, so suspicion is on the inlined `do_initcall_level`
  loop in `kernel_init` (fn pointer computation / register allocation
  across the loop). Next step: breakpoint the inlined indirect call
  and inspect the fn wire.
* `__cleanup__` on break/continue/goto exits is not yet emitted.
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
