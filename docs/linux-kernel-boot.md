# Booting a CFabric-compiled x86-64 Linux kernel

Status as of the December 2026 session: a purely CFabric-compiled
`allnoconfig` x86-64 bzImage boots all the way to
`VFS: Unable to mount root fs` (the expected endpoint without an
initrd) with a CFabric banner. With an initramfs, `/init` execs, prints
its marker to the serial console and powers off — the boot milestone
is met (see below for the last bugs that blocked it). The same kernel
also builds end-to-end without make via `cfpkg kernel linux build`
(see "Building without Kbuild" below), in less wall time than either
Kbuild route. The same pipeline runs from a Windows x86-64 host with the
CFabric-built `cfabric.exe` and `cfpkg.exe` (under Wine, native Windows, or
from WSL through Windows interop; see "Windows-hosted kernel build" below).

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

With the test initramfs (`/tmp/opencode/initrd.cpio`, a static `/init`
that prints a marker, syncs, and requests poweroff), add
`-initrd /tmp/opencode/initrd.cpio` and `rdinit=/init` to the cmdline.
Expected tail of the serial log:

```
Run /init as init process
CFABRIC BOOT OK: reaching initramfs /init
reboot: Power off not available: System halted instead
```

(`allnoconfig` has no ACPI poweroff, so QEMU stays until the `timeout`
watchdog kills it — rc=124 with the marker printed is success, the
same behaviour as the GCC-built oracle kernel.)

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
* A full clean build takes ~11 s wall at `-j32` (~120 s user; measured
  10.5 s wall / 119 s user for the clean rebuild that verified the
  final milestone). CFabric dominates; external tools (as/ld) are a
  few percent. Per-TU processes are already faster serially than GCC
  (`-j1`: ~100 s vs ~149 s); see "Building without Kbuild" below for
  why an in-process batch mode did not help.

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

Bugs fixed on the way from a working exec to a printing `/init`:

* **Branching ternary coerced the false arm to the true arm's type**
  instead of the common type. With a 32-bit true arm,
  `DEFAULT_MAP_WINDOW` (inside `TASK_SIZE_LOW`) truncated to
  `0xfffff000`, `randomize_stack_top` returned a bogus stack top, and
  exec failed with `-EFAULT` in `setup_arg_pages`. Fixed in
  `c_synth_expr.inc` to coerce to the common type `rt`.
* **`__transparent_union__` was ignored**: `release_pages` dereferenced
  its by-value union argument as if passed by reference, indexing the
  page array from its first element's value. Transparent-union types
  are now marked on the type and their parameters passed as scalars.
* **`COUNT_ARGS()` returned 1 for an empty pack**: macro-argument
  collection in `c_lexer.c` added a phantom empty argument for `()`
  invocations of pure-pack variadic macros, so the pack never looked
  empty and `,##X` never elided. Every 2-arg `strscpy()` in the kernel
  therefore expanded to the 3-arg form with size 0: `console_setup`
  copied nothing into its buffer, the serial console never matched
  `console=ttyS0`, and `/dev/console` open failed with `-ENODEV`.
  The phantom argument is now collected only when the macro has
  fixed (non-pack) parameters, which also restores named-pack `,##X`
  elision. This unblocked `console_on_rootfs()`.
* **`/init` died in exec teardown — the real `trap_init` was never
  called.** `init/main.c` defines the cross-architecture fallback
  `void __init __weak trap_init(void) { }`, and `start_kernel` calls
  it in the same TU. CF's empty-body call elimination (a call whose
  callee body is `{}` is dropped as a no-op) folded that call away,
  so `idt_setup_traps` never installed the default exception gates:
  dumping the IDT at `Run /init` showed gates 0,2,4–13,15–31 still
  pointing at `early_idt_handler_array` (only the explicitly installed
  vectors 1/3/14 were correct). Once `__INIT` text is marked NX, any
  `#UD`/`#GP`/`#DF` during exec fault handling dispatched into it and
  died — which is why the symptoms varied run to run (`bad pmd` print
  with a return-address or a perfectly valid PMD value, NX instruction
  fetch at `early_idt_handler_array+0x36/0x75`, silent double fault,
  `-E2BIG` from exec, bad RSS counters). A weak definition is only a
  fallback: empty-body elimination and synth inlining now skip weak
  callees, and the optimizer's pure-call effect/equivalence reasoning
  skips preemptible callees (`cf_preemptible_function`, the predicate
  the IR inliner and the x64 backend already used), leaving a
  symbolic GOTPCREL call the linker binds to the strong definition
  in `arch/x86/kernel/traps.c`. The kernel has many more such stubs
  (`__weak poking_init`, `pgtable_cache_init`, `arch_task_cache_init`,
  `release_thread`, …); the fix is generic. Note the related
  discovery from bisecting this bug: CF's internal aggregate
  convention choices are only self-consistent among CF objects (see
  Open issues), which polluted GCC-object substitution experiments.

* **Global `__aligned(N)` truncated through `uint8_t`** (again, at
  the recording sites): `gv->alignment = (uint8_t)al` in global and
  static-local registration truncated 4096 to 0, so the vDSO image
  (`__aligned(PAGE_SIZE)` on `raw_data` in `.data..ro_after_init`)
  landed at an unaligned address in `vmlinux`. The kernel mapped
  the vDSO pages from the page containing it, so the ELF header sat
  at `vdso_base + 0x831` while glibc read it at `vdso_base` and
  walked garbage program headers (`#GP` in `_dl_non_dynamic_init`
  on the first `/init` instructions; exec and auxv verified
  correct live). The Kbuild+shim link had placed the section
  page-aligned by luck of archive ordering; the cfpkg
  single-archive link did not. Fixed to `uint16_t` at both sites
  (`c_synth.c`, `c_synth_init.inc`); the section now carries
  alignment 4096 in the object.

* **Struct return read from a dead stack frame** (the intermittent
  early-boot corruption): the C frontend and x64 backend returned the
  address of a struct temporary in the callee's own frame, and the
  caller copied the record from that address *after* `ret`. An
  interrupt between `ret` and the copy reuses the dead frame for
  `pt_regs`, so the caller reads garbage. It corrupted direct-map
  page tables (`pfn_pte` returned the pgprot instead of the PTE,
  filling the direct-map PTE page with `PAGE_KERNEL` for PFN 0),
  slab freelist pointers (a `kernfs_node_cache` freepointer holding a
  code pointer, then a saved-EFLAGS value `0x10292`) and page-table
  pages; the rate depended on host load (~4% unloaded, ~20% under
  load, and 3/3 deterministic under QEMU `-icount shift=8,sleep=off`).
  Fix: x86-64 struct returns now pass the caller's result buffer
  address in `r10` (the call node's `in2`); the callee prologue saves
  `r10` and `OP_RET` copies the record into that buffer (direct
  load/store for 1/2/4/8/16-byte records, `rep movsb` otherwise) and
  returns the buffer address in `rax`. Core, extern and indirect calls
  are covered; the C synth marks callees (`IPCore.sret_r10`) and
  indirect calls (`imm` bit 28). Verified with 15/15 + 5/5 clean
  boots including 3/3 under the icount repro that failed 3/3 before,
  and two clean builds byte-identical (760 objects, vmlinux, bzImage).
  Regression coverage: `test_struct_return_by_value` in
  `tests/cfpkg/test_cfpkg.py`.

* **ILP32 integer literal types** (found while bringing up `-m16` setup
  C): `int_literal_type()` only had special cases for 16-bit targets, so
  on ILP32 (i386, arm32, rv32, ppc32, mips32, or1k, sh2, xtensa, m68k)
  `1UL`/`1L` were typed `unsigned long long`/`long long` (64-bit),
  generating 64-bit arithmetic for 32-bit constants. The lexer also
  collapsed `L` and `LL` into one token bit, so `0x0000f0ffULL` was
  indistinguishable from `UL`. Result: huge code and truncated 64-bit
  static initializers (the setup GDT entries lost their upper dwords, so
  the `ljmpl $__BOOT_CS` in `protected_mode_jump` triple-faulted).
  The lexer now records a long-long bit (`sfx & 8`) and
  `int_literal_type()` models ILP32 (`int`/`long` 32-bit, `long long`
  64-bit) and ILP16 correctly.
* **IA-32 inline assembly gaps** (also for `-m16` setup C):
  `synth_x86_asm()` now supports named operands (`[name]`), memory
  constraints (`"m"`/`"+m"`/`"rm"`, staging the operand address in a
  register), matching constraints (`"0"`, `"1"`, …), combined
  constraints (`"=qm"`, `"Ir"`, `"bdS"`, …), flag outputs
  (`"=@ccc"`), numeric local labels (`1:`/`1f`/`1b`), and code16gcc
  encoding. Scalars passed to `"m"` operands are marked stack-resident
  by a prescan (both in the function body and, for synth-inlined
  callees, their bodies) instead of being treated as register values.
  Inline assembly inside bodies that compact-object mode discards
  (unreferenced `static inline` definitions with x86-64-only
  constructs) is tolerated rather than aborting the TU. The standalone
  assembler was also fixed for system/x87 instructions used by setup C:
  `mov %cr0,%eax` (`0F 20/22` without `0x66`), `fnstsw`/`fstsw`
  memory form (`DD /7`, not `DF /7`), `lgdtl`/`lidtl` prefixes and
  memory operands, `lcall` through memory, and `[ebp]`-style base
  displacements.
* **IA-32 `-m16` (code16gcc) code generation**: the IA-32 backend emits
  16-bit real-mode code with a 32-bit register model and operand/address
  prefixes only where needed (`66` for 32-bit operands, `67` for 32-bit
  addressing, native `[bp+disp8/16]` frame accesses without `0x67`,
  `66 E8`/`66 C3` call/ret, rel16/rel8 intra-function branches, 4-byte
  stack alignment, only-used callee saves), plus `OP_REG_READ`/
  `OP_REG_WRITE` for register-`asm()` variables and `.code16` encoding
  in `synth_x86_asm`. All 21 setup C files compile with `cfabric
  --arch=i386 --grow-buffers -m16 -Os` and link through the internal
  `cfpkg kernel tool ld`; the setup `.S` files use the standalone
  assembler. The resulting full-CF setup image fits the real-mode
  limit:
  - inline asm template, constraint and clobber text lives in a
    non-emitted metadata pool (`TOK_META_STR`, `g_cf.meta_pool`),
    shrinking setup `.rodata` from 12.5 KB to 1,942 bytes;
  - `-Os` skips size-unprofitable IR passes (`inline`, `if_convert`,
    `loop_peel`, `loop_unroll`), avoids expanding repeated non-trivial
    static-inline helpers, and uses clobber-aware caller-saved register
    allocation (`eax`/`edx` plus one pinned callee-saved flop, with
    `ecx` left as scratch); scalar `-mregparm` parameters can stay in
    their incoming registers when no call/clobber overlaps them;
  - constants fold into ALU/CMP/branches, memory stores (including
    `and [mem], 0` zeroing), `RET`, `ARG` and `FFLOP_WR`; zeroing and
    `setcc` results use short `and`/`movzx` forms; ALU/CMP/branch
    operands fold single-use memory loads and constant indexes; RMW
    slot updates and self-copy slot writes are folded; late branch
    fusion turns compare+setcc/test+branch sequences into direct
    flag-consuming branches; single-write flop forwarding removes
    redundant slot traffic; inline asm operands are staged directly
    with clobber masks;
  - frame-relative memory uses 16-bit `[bp+disp]`; stack arguments push
    spilled/folded values directly from memory; absolute indirect calls
    use `66 FF 15 disp32`; a post-emission pass relaxes forward rel16
    branches to rel8 and rewrites existing short/shared-epilogue branch
    displacements after layout;
  - spilled `CONST` nodes no longer emit dead stores, ALU/CMP with a
    constant uses immediate forms, `load_int_op()` reuses constant home
    registers, and the shared ELF32 globals writer keeps NOBITS `.bss`
    out of `.data` (setup `.data` shrank from 5,440 to 464 bytes).
  Linked all-CF setup result: `_end = 0x7f90` (32,656 bytes; `.text`
  0x5d48 = 23,880, `.inittext` 0x1b6 = 438, `.rodata` 0x796 = 1,942,
  `.data` 0x1d0 = 464, `.bss` 0x1380 = 4,992), 112 bytes below
  `setup.ld`'s `ASSERT(_end <= 0x8000)` and down from 96,032 bytes.
  A clean full build with a poisoned `PATH` (fake failing `gcc`, `cc`,
  `ld`, `as`, `objcopy`, `awk`, `sh`, `make`, etc. shadowing the host
  tools) succeeds in ~29 s; the bzImage boots 5/5 normally and 3/3
  under QEMU `-icount shift=8,sleep=off`; two clean builds are
  byte-identical (760 objects, `built-in.a`, the intermediate
  `vmlinux` images, `System.map`, `setup.bin`, `bzImage`). The setup C
  objects are compiled by `cfabric`; no external gcc/binutils/awk/shell
  invocation remains in `cfpkg kernel linux build`.

Regression coverage lives in `tests/core/test_correctness_fixes.py`
(257 checks), including object-level checks for the `%c[func]` direct
call, symbolic `"m"` RIP-relative encoding, `_Generic` after a branch,
`__aligned(256)` sizing, `__aligned(4096)` section alignment,
`__cleanup__` exit paths, `CONST - 0` folds,
for-loop cleanup fallthrough, the branching-ternary common-type rule,
transparent-union parameters, the asm encodings above, and the
weak-hook call (`W` symbol, GOTPCREL reloc, call present).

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
* **Read the first exception in `-d int`, in order**: the *last*
  exception in the log is usually cascade noise. In the exec-teardown
  bug the first fatal event was a `#PF` in `exc_page_fault` handling /
  a fetch fault whose RIP was `early_idt_handler_array+N*9` — exact
  multiples of the 9-byte early-handler stride, pointing straight at
  a wrong IDT gate rather than at corrupted page tables.
* **Dump machine state at a milestone breakpoint**: breaking at
  `run_init_process` and reading memory through the stub (IDT gates,
  user stack, registers) settled several hypotheses at once — e.g.
  that `/dev/console` actually opened and the ELF entry/stack were
  correct, so the loss was in exception dispatch, not exec or tty.
  A hardware breakpoint at the `pmd_install` return site
  (`pmd_install+0x381`, the exact value printed by a `bad pmd`
  warning) checked the struct-return pointer on every hit.
* **Object substitution (GCC object in place of a CF one)** can bisect
  a miscompiled TU, but only within ABI-compatible clusters: CF
  passes aggregates by reference internally, so a GCC caller of a
  CF `pte_t`-by-value function (or vice versa) crashes for ABI
  reasons unrelated to the bug under test — e.g. swapping
  `mm/memory.o` alone died in `pte_mkwrite` dereferencing a PTE value
  as a pointer, and swapping `arch/x86/mm/pgtable.o` alone died in
  `set_pte_vaddr` (CF `set_fixmap` callers pass `pte_t` by reference).
  Swap whole clusters (both callers and callees) or don't swap.

## Building without Kbuild: cfpkg kernel

`cfpkg kernel` (see `tools/cfpkg/kernel.c`) is the driver that builds
kernels without Kbuild/make and without external binutils helpers.
`kernel` is the umbrella for all kernel targets (Linux today;
Vinix/Darwin-style targets plug in alongside); Linux-specific pieces
live under `kernel linux`, shared binary tools under `kernel tool`.

Implemented so far (Phase 1 + tools):

* `cfpkg kernel linux config <srcdir>` — Kconfig compatibility
  Phase 1. Reads `<srcdir>/.config` and writes
  `include/generated/autoconf.h` + `include/config/auto.conf`
  following `scripts/kconfig/confdata.c` rules exactly: `y` →
  `#define CONFIG_X 1`, `m` → `#define CONFIG_X_MODULE 1` (autoconf.h
  only), strings quoted/escaped in autoconf.h but raw and unquoted
  in auto.conf, unset symbols omitted from both, heading carries
  `Linux/<arch> <version>` from the Makefile and the arch-detecting
  `CONFIG_X86_64`/`CONFIG_ARM64`/… symbol. Verified set-identical
  to kbuild's own generated files for the allnoconfig tree
  (symbol order follows `.config`; kbuild uses hash order, which is
  immaterial to compilation).
* `cfpkg kernel tool ar <out.a> <obj>...` — deterministic GNU ar
  writer (symbol index `/`, long-name table `//` with GNU's
  space-blanked special-member header and trailing-newline
  terminator, mode fields `0`/`644`). Byte-identical to
  `ar rcsD` on tested archives including long member names.
* Reproducible builds: utsversion/compile.h stamps are pinned by
  default (build `#1`, epoch date, `cfabric@reproducible`) instead of
  incrementing `.version`/wall-clock time. Standard kbuild env vars
  override: `KBUILD_BUILD_TIMESTAMP` (verbatim date string),
  `SOURCE_DATE_EPOCH` (UTC date derived from it; also honored by
  cfabric's `__DATE__`/`__TIME__`), `KBUILD_BUILD_VERSION`,
  `KBUILD_BUILD_USER`, `KBUILD_BUILD_HOST`. Two clean builds of the
  same tree produce byte-identical objects, `vmlinux` and `bzImage`.
* `cfpkg kernel tool objcopy-binary <in> <out> [section...]` —
  ELF32/ELF64 little-endian `objcopy -O binary`: PT_LOAD segments
  laid out by `p_paddr` with zero-filled gaps, or named sections
  laid out by `sh_addr` (NOBITS spans zero-filled). Byte-identical
  to GNU objcopy on `vmlinux` and on `setup.elf`.
* `cfpkg kernel tool gzip <in> <out>` — gzip stream with fixed-Huffman
  DEFLATE blocks (MTIME 0). The boot decompressor accepts any valid
  gzip (32.5 MB vmlinux.bin -> 4.8 MB; system `gzip -9` gives
  4.0 MB). Roundtrips
  through `gzip -d` (empty input, random data, 30 MB image).
* `cfpkg kernel tool mkpiggy <piggy.gz> <out.S>` — same assembly
  output as `arch/x86/boot/compressed/mkpiggy.c` (lengths from the
  gzip ISIZE trailer).
* `cfpkg kernel tool ld [ld args...]` — internal linker-script linker
  replacing GNU ld for every kernel link: the fixed-layout ELF32
  realmode and setup images, the ELF64 `-pie` compressed decompressor,
  the vDSO shared object (SysV + GNU hash, version script, `.dynamic`),
  and the final ELF64 `vmlinux` linked from `built-in.a` with
  `arch/x86/kernel/vmlinux.lds`. Supported script subset: `SECTIONS`,
  input-section patterns (`*`, `?`, `[...]`), `SORT`/`SORT_BY_NAME`,
  `KEEP`, `CONSTRUCTORS`, `AT()`, `ALIGN`, `ADDR`/`SIZEOF`/`ABSOLUTE`,
  symbol assignments, `PROVIDE`/`HIDDEN`/`PROVIDE_HIDDEN`, `ASSERT`,
  `PHDRS` (incl. `FILEHDR`/`PHDRS`), fill patterns, explicit section
  addresses, `(INFO)` sections, `/DISCARD/`, `BYTE`/`SHORT`/`LONG`/
  `QUAD`, and `VERSION`. Handles x86-64/i386 relocations (including
  GOTPCREL→LEA relaxation so no `.got` is materialized), `--emit-relocs`,
  `--build-id=sha1`, archives under `--whole-archive`, and GNU-style NOP
  padding of executable sections. Verified against GNU ld on the 6.12
  tree: the linked `realmode.bin`, `compressed/vmlinux.bin` and the
  realmode relocs table are byte-identical to GNU ld's output; `setup.bin`
  differs only because GNU ld deduplicates `SHF_MERGE|SHF_STRINGS`
  strings (setup still fits below 0x8000); the kernel built with the
  internal linker boots 18/18, including 3/3 under the `-icount
  shift=8,sleep=off` repro, and two clean builds are byte-identical
  (760 objects, `vmlinux`, `bzImage`). The build succeeds with a
  poisoned `ld` on `PATH` that is never called.

What a `--c-batch` in-process multi-TU mode measured (prototyped,
then dropped): compiling 5 representative kernel TUs took 1.7 s in
one process vs 1.65 s as five sequential processes — the included-
file text cache and negative-probe cache already persist per
process, and the remaining per-TU cost is tokenization plus
synthesis, which a shared process does not avoid. Worse, later TUs
in the same process produced *different* objects than single-TU
compilation (statically-defined bodies synth-inlined and pruned
that a fresh process keeps, extra `__sl_*` static locals): the C
frontend resets the obvious counters per TU (`cf_reset_ir`,
`reset_synthesis`) but enough cross-TU state (object-IR batching,
inline caches, symbol registries) survives to change codegen.
Per-TU `cfabric` invocations therefore remain the driver model; a
correct batch mode needs a full cross-TU state audit first (see
Open issues).

`cfpkg kernel linux build <srcdir>` now runs the whole pipeline
without make (verified end-to-end on the allnoconfig tree: the
resulting bzImage boots to the `/init` marker and to the VFS panic,
exactly like the Kbuild+shim build):

1. Phase 1 config generation (above), then generated headers:
   `bounds.h`/`asm-offsets.h` (transformed `bounds.c`/`asm-offsets.c`
   compiled by cfabric as a probe object; values read back from its
   symtab),
   `timeconst.h` (the `kernel/time/timeconst.bc` arithmetic
   reimplemented in C — no external `bc`), `utsrelease.h`,
   `uapi/linux/version.h`, `utsversion.h` (+ the
   `init/utsversion-tmp.h` placeholder and `.version` bump),
   `compile.h` (compiler identity captured from
   `cfabric --version`), the x86 syscall headers
   (reimplementing `syscallhdr.sh`/`syscalltbl.sh`), and asm-generic
   wrapper headers (mandatory-y minus arch-provided, plus generic-y),
   `orc_hash.h` (SHA1 of the `orc_types.h` excerpts, in C),
   `lib/crc32table.h` and `drivers/tty/vt/consolemap_deftbl.c`
   (tree hostprogs, reimplemented in C), `arch/x86/lib/inat-tables.c`
   (the tree's awk script reimplemented in C), `arch/x86/kernel/cpu/capflags.c`
   (mkcapflags.sh reimplemented in C), every `*_shipped` copy distclean removed, and
   `usr/initramfs_inc_data` (newc writer for the default cpio
   list; a non-empty `CONFIG_INITRAMFS_SOURCE` is rejected
   explicitly). Header generation order matters: wrappers and
   syscall headers first, then bounds, `timeconst.h`, then
   asm-offsets. All verified byte-identical to the
   kbuild-generated files (uts/compile headers excepted for
   build number/date and builder identity).
2. The vDSO image (`vdso.lds`, the `vobjs` with CFL flags,
   `vdso64.so.dbg` link, strip, and a C reimplementation of
   `vdso2c`) and the realmode image (`rm/` objects assembled by
   cfabric itself via `-E` + the standalone assembler, `pasyms.h`
   from nm output, `realmode.lds`, `elf_i386` link, binary
   extraction, and the `relocs` host tool built from the tree's
   own sources).
3. Makefile enumeration (root `Kbuild` descent, per-directory
   Kbuild-or-Makefile, composites, `lib-y`/`always-y`) and per-TU
   effective flag generation — verified against kbuild's `.cmd`
   records: TU set matches (678 C TUs) and effective flag sets
   match for 678/678.
4. TU compilation in-tree: C via cfabric (fork pool, `-jN`,
   mtime freshness), main-kernel/vDSO/realmode/compressed/setup `.S`
   via cfabric's standalone x86 assembler; composites via the internal
   `ld -r`;
   `init/version-timestamp.o` by its special rule. 700 TUs built
   with 0 failures in ~5 s wall at `-j32`; 778 of the oracle
   tree's 792 objects are byte-identical after a cfpkg build
   (the exceptions are the alignment-fixed `vdso-image-64.o`,
   timestamp-bearing objects, identity-token kallsyms objects,
   and the final relocatable link).
5. `built-in.a` via the internal `ar`, the multi-pass kallsyms
   link (dummy → pass1 → pass2 → final, comparing kallsyms object
   sizes like `link-vmlinux.sh`; the generator reimplements
   `scripts/kallsyms.c` filtering/sorting but uses identity
   tokens instead of the compression optimizer — valid, just
   larger), `System.map` generation, and the final `vmlinux` link
   with a cpp-generated `vmlinux.lds`.
6. bzImage assembly: inner stripped-ELF `vmlinux.bin` (+ relocs
   appended when `CONFIG_X86_NEED_RELOCS=y`), DEFLATE-gzip
   compression (the kernel decompressor accepts it; the image is
   ~4.8 MB), `piggy.S` via mkpiggy, compressed
   and assembly objects via cfabric (including `head_64.S`, setup and
   `-m16` setup C), compressed `vmlinux` link, `zoffset.h`, setup
   `setup.elf` link via the internal linker, and the `tools/build`
   concatenation/CRC logic reimplemented in C.

Internalized since the hybrid phase (all verified against the system
tools on the v6.12 allnoconfig tree, whose bzImage boots to `/init`):
`objcopy -S/-R` strips (`vdso64.so`, inner `vmlinux.bin`) via the
`objcopy-strip` ELF rewriter; `ld -r` composites via the internal
partial linker; the `gcc -E` steps for all four `.lds.S` scripts via
`cfabric --preprocess-only`; bounds/asm-offsets via a cfabric-compiled
probe object read back through its symtab (no gcc `-S`); `awk` for
`inat-tables.c`, `sh` for `capflags.c`, and the `gen_crc32table` /
`mkcpustr` hostprogs, all reimplemented in C in `kernel.c`.

No external tools remain in a `cfpkg kernel linux build`: all C and
`.S` TUs (main kernel, vDSO, realmode, compressed decompressor and
`-m16` setup code) are compiled/assembled by cfabric, all links use
the internal linker, and `objcopy`/`ar`/`relocs`/hostprogs are
reimplemented in C. cfabric's assembler frontend encodes standalone
x86/x64 assembly through the same encoders as inline asm (two-pass
labels, relocation descriptors, extern patching at link finalize,
PLT32/PC32/ABS32/64 relocs in objects, per-section buffers with
`.pushsection`/`.popsection`, `.macro`/`.rept` expansion, conditional
assembly, SSE registers, and `.code16` with native 16-bit addressing,
rel16/rel8 branches and ABS16 relocs); the kernel tree's assembly
avoids GOT forms (`@GOTPCREL` is still not supported for arbitrary
GAS input). The compressed C objects are compiled with cfabric (the
`&sym±const` absolute fold is gated off under `-fPIE`, whose ABS64
relocs the `-pie` compressed link rejects), `piggy.o`/`kernel_info.o`/
`idt_handlers_64.o` and the kallsyms tables are generated directly as
ELF objects by cfpkg, and the `conmakehash` hostprog is built with
cfabric itself. `-mregparm` and `-m16` (code16gcc) are implemented in
the IA-32 backend. `CONFIG_SMP` kernels do not yet work: with
`CONFIG_CC_HAS_NAMED_AS` the percpu headers emit `__seg_gs`
named-address-space types, which cfabric parses but whose
segment-displaced codegen is not implemented (percpu accesses
would be absolute), so the documented test config keeps
`CONFIG_SMP` off. Not yet replicated:
objtool (so `.orc_unwind` sections are absent — unwinding works via
frame pointers at a degraded level), the sorttable pass, and a
linker-script-capable internal ld / GAS-grade internal assembler.

### Windows-hosted kernel build

The same `cfpkg kernel linux build` pipeline runs on a Windows x86-64 host
using the CFabric-built `cfabric.exe` and `cfpkg.exe` — no MinGW, MSVC,
Windows SDK, make, shell, awk, gcc or binutils is needed on the Windows side.
The complete guide (building the pair, preparing the kernel tree and
`.config`, Wine vs native Windows command lines, boot checks, troubleshooting
and implementation notes) is in
[`docs/windows-target.md`](windows-target.md#building-a-linux-kernel-from-windows).

Quick path from a Linux checkout:

```sh
make windows-host
cp -a /path/to/linux-6.12 /tmp/opencode/linux-win
make -C /tmp/opencode/linux-win mrproper
cp /path/to/reference.config /tmp/opencode/linux-win/.config
CF_WIN_MSVCRT=1 WINEDEBUG=-all wine build/windows-host/cfpkg.exe \
    kernel linux build Z:/tmp/opencode/linux-win
```

On native Windows run `cfpkg.exe kernel linux build C:\work\linux-6.12` with
`CF_WIN_MSVCRT=1` set. From WSL without Wine, invoke the PE executables
directly through WSL interop with the environment forwarded and a Windows
tree path:

```sh
export WSLENV=CF_WIN_MSVCRT
export CF_WIN_MSVCRT=1
build/windows-host/cfpkg.exe kernel linux build 'C:\work\linux-6.12'
```

`Z:` is Wine's mapping of the host `/`; `winepath -w` / `wslpath -w` print the
Windows form of a path. The tree must already contain `.config`
(the driver does not run Kconfig) and be writable because generated headers
and objects are written in-tree. The config must be x86-64, keep
`CONFIG_SMP=n`, leave `CONFIG_INITRAMFS_SOURCE` empty, and enable
`BLK_DEV_INITRD`, `BINFMT_ELF`, `DEVTMPFS` and `DEVTMPFS_MOUNT` to boot an ELF
`/init`. See [`docs/windows-target.md`](windows-target.md#building-a-linux-kernel-from-windows)
for why and for the clean-tree preparation.

Kernel-specific adjustments on the Windows host:

- `cfpkg.exe` resolves `cfabric.exe` beside itself (via `GetModuleFileNameA`
  when the launcher passes only a basename), `$CFABRIC` or `PATH`, and
  spawns it sequentially through a `CreateProcessA` runner with standard
  Windows argument quoting (preserving `-DKBUILD_MODNAME="..."` and paths
  with spaces) and inherited stdio handles. Wine's `_spawnvp` did not quote
  arguments correctly.
- On Windows x64, `setjmp`/`_setjmp` calls zero `rdx` (the CRT's
  `_JUMP_BUFFER.Frame` slot) so `longjmp` takes the direct restore path
  instead of requesting SEH unwinding that a CFabric PE cannot provide. This
  matters for the compiler's soft-fail path when a dead static inline
  function contains inline asm the i386 encoder rejects (the real-mode setup
  headers carry such a function).
- Every `cfabric.exe` invocation carries an explicit Linux target: `x86_64-linux`
  for main-kernel, vDSO, compressed and kernel linker-script inputs, and
  `i386-linux` with `--arch=i386` for realmode, `-m16` setup and their linker
  scripts. Without these, the Windows compiler's default Windows target
  leaked OS macros and COFF object output into the build.
- `conmakehash` gets an `.exe` suffix, replacement renames use `MoveFileExA`,
  the Win32 `readdir` shim returns the first entry, and `timeconst.h` is
  computed with the 64-bit `tc_muldiv` helper because the Windows CRT does
  not provide `__udivti3` for 128-bit division. The resulting `timeconst.h`
  is byte-identical to the kbuild baseline.
- Fork/parallel pools degrade to sequential child-process execution on
  Windows, so all 695 reference TUs compile serially. `-jN` is accepted but
  does not add parallelism.

Validation on the reference 6.12 config (Wine 10.0 over Linux, compared with
the POSIX-hosted build):

- **Build:** 695 TUs compiled, 0 skipped-up-to-date, 0 failed; 760 object
  files. `vmlinux` 23,991,816 bytes, `arch/x86/boot/compressed/vmlinux`
  4,152,648 bytes, `arch/x86/boot/bzImage` 4,169,728 bytes, `setup.elf`
  105,704 bytes. A clean build takes about four minutes under Wine (serial)
  versus 9.1 s wall for the native `-j32` pipeline.
- **Setup payload:** the all-CFabric `setup.elf` has `_end = 0x7fc0`
  (64 bytes below `setup.ld`'s `0x8000` assert), versus `0x7f90` from the
  POSIX-hosted compiler; `.rodata`, `.data` and `.bss` sizes match and the
  difference is 48 bytes of setup `.text` between the two compiler host
  builds.
- **Boot:** the QEMU command from the top of this document (with a 50 s
  watchdog, since the reference config has no ACPI poweroff and can spend
  30 s at the video-mode prompt) reaches
  `Linux version 6.12.0 (cfabric@reproducible) (gcc (CFabric 1.6.0) 14.2.0) #1 Thu Jan  1 00:00:00 UTC 1970`,
  `Run /init as init process`, and
  `reboot: Power off not available: System halted instead` — the same endpoint
  as the POSIX-hosted baseline, which the Windows build matches. The test
  initramfs marker is swallowed by an initial-console warning on both builds;
  reaching `Run /init as init process` is the success criterion.
- **Reproducibility:** two clean Windows-hosted builds produced byte-identical
  complete trees (87,510 files), including all 760 objects, `vmlinux` and
  `bzImage`, with the pinned epoch/build stamps.
- **Tests:** `make test-windows-host` runs the smoke, cross-ELF, `.S`
  preprocessing, self-hosted relink (`self-cfabric.exe`) and cfpkg kernel-tool
  checks under Wine or WSL interop; setting
  `CF_WIN_KERNEL_SRC=/path/to/configured/linux` (or the older
  `CF_WINE_KERNEL_SRC`) adds this full kernel build. CI's `windows-target` job
  runs `make test-windows-host` without the optional kernel tree because it
  needs an external source tree and several minutes.
- **Native Windows (no Wine):** on WSL2 (Debian, Windows 10 19045,
  `WSLInterop`), invoking the Windows-hosted pair directly from WSL with
  `WSLENV=CF_WIN_MSVCRT CF_WIN_MSVCRT=1` passed `make test-windows-host`,
  compiled 704 TUs with 0 failures (`bzImage built`, `setup.elf` `_end =
  0x7fc0`), and booted under QEMU to `Run /init as init process` plus the
  initramfs marker and `System halted instead`. This check exposed and fixed
  the `CreateFileA` import classification, `X_OK` executable checks,
  sibling-cfabric lookup, and x64 `setjmp` frame slot noted above.

The kernel pipeline gaps listed under "Open issues" below apply equally to
Windows-hosted builds (`CONFIG_SMP` unsupported, non-empty
`CONFIG_INITRAMFS_SOURCE` rejected, objtool/sorttable skipped, x86-64 only).
On the Windows host side the compiler is the C/x86 subset (other frontends,
checked C, ARM64 Windows output and `libcfabric` remain POSIX-host-only); the
resulting kernel images themselves are ordinary Linux ELF/bzImage binaries
and are identical in structure to POSIX-hosted ones.

Clean-build timing matrix (allnoconfig tree, `make distclean`
plus restored `.config` before each; wall / user+sys CPU):

| build | `-j32` wall | `-j1` wall |
|---|---|---|
| GCC via kbuild | 17.5 s (356 s CPU) | 151.4 s (152 s CPU) |
| CFabric via kbuild shim | 12.0 s (182 s CPU) | 99.8 s (100 s CPU) |
| cfpkg pipeline | 10.9 s (145 s CPU) | 73.7 s (73 s CPU) |
| cfpkg pipeline (flop worklist + var-cache bounds) | 9.8 s (106 s CPU) | 57.7 s (57 s CPU) |
| cfpkg pipeline (+ flop lazy copies, synth hashes, DEFLATE) | 9.1 s (99 s CPU) | 54.8 s (55 s CPU) |

The cfpkg pipeline is the fastest at both parallelisms; its
serial CPU is also the lowest because it skips kbuild's per-TU
fixdep/objtool/recordmcount script overhead (objtool is not yet
run at all — see Open issues). Per-phase breakdown
(`CFPKG_KERNEL_TIMING=1`, seconds; `-j32` / `-j1`):

| phase | `-j32` | `-j1` |
|---|---|---|
| enumerate + collect | 0.04 | 0.04 |
| config | 0.00 | 0.00 |
| headers | 2.15 (1.85 after parallel generation) | 2.13 |
| vdso-image | 0.13 | 0.13 |
| realmode | 0.28 | 0.28 |
| compile-tus (700 TUs) | 5.08 (3.85 after flop/var-cache, 3.48 after lazy+DEFLATE+parallel) | 67.85 (51.89 after flop/var-cache, 49.30 after lazy, 48.95 after sparse meets) |
| composites | 0.04 | 0.04 |
| archive | 0.04 | 0.04 |
| vmlinux-lds | 0.01 | 0.01 |
| kallsyms-passes | 0.40 | 0.40 |
| final-link | 0.12 | 0.12 |
| images (compressed+setup+bzImage) | 2.09 | 2.12 |

TU compilation dominates serial time (~89%); at `-j32` the
fixed costs (headers ~1.9 s — bounds/asm-offsets probe compiles,
hostprog builds, shipped-file copies — and images 2.2 s —
compressed/setup object compiles plus the DEFLATE-gzip write)
are ~45% of wall. The cfpkg-built bzImage used to intermittently
lose the `/dev/console` open in `console_on_rootfs` (and the
kbuild+shim build intermittently crashed in `/init` signal
delivery). Root cause found: cfpkg's builtin-cpio generator
parsed `nod` lines off by one word (reading the device-type
word as major and major as minor), so the builtin
`/dev/console` node got rdev (0,5) instead of (5,1) and
`filp_open` failed with ENXIO; the external initrd's correct
node could not replace it. Fixed in cfpkg's
`gen_initramfs_inc` (words[6]/words[7]); boots are now clean
3/3 with the /init marker printing (poweroff then halts, as on
GCC with this config). The separate intermittent `/init` crash
(`Bad page map`/`Corrupted page table` during exec, PTE holding a
kernel-pointer-like value such as `fbffffff813614e7`, or a `#PF` in
`rep_stos_alternative`/`clear_page_orig`) was the by-value
struct-return bug described above: page-table corruption caused by
reading a returned struct from the callee's dead stack frame. Fixed by
the x86-64 `r10` struct-return buffer.

Compile-time work (per-TU phase profile via `CF_LINK_TRACE` over a
40-TU sample: lex 36%, synth 41%, opt 20%, PnR 2%, emit ~0%;
header-only variants show ~95% of lex and 30-80% of synth is
re-processing the same headers in every TU — the structural win
left is sharing parsed header state across TUs in persistent
batch workers, J workers for `-jJ`, so total header work is
J-fold instead of 700-fold at any parallelism): the flop
constant-propagation fixpoint is now a worklist (blocks are
re-transferred only when their IN state changed, with an
analytic pop cap from the lattice height) with epoch-tagged
definition-point snapshots (the rewrite pass re-records in block
order as before), a direct slot->index map instead of linear
scans, a one-pass dead-write precomputation, and a two-pass
condition-key collection. Speculative-parse variable-cache
snapshots copy only the live slot prefix
(`[0, s_cur_core->num_locals)`) instead of all 16384 slots.
Together: serial compile-tus 67.85 s -> 48.95 s, `-j32` wall
10.9 s -> 9.1 s (fixed header/image phases dominate there),
objects unchanged (sampled). The variable-cache reset at every
branch (`flush_and_invalidate_flops`) and at function entry now
also covers only the high-water mark of slots ever allocated
(one-time seed, updated on every flush) instead of all 16384
slots, and the per-callsite `CF_PARAM_DEBUG` env probe in
`record_param_consts`/`finish_call_by_name` is cached. Note tightening
the flop size cap to skip large cores is NOT viable: the folds
are load-bearing — skipped folds leave calls to header-defined
THP helpers whose definitions are never emitted
(`undefined reference to copy_huge_pud` etc.), the same failure
mode as the earlier reverted worklist attempt. `CF_FLOP_TRACE=1`
prints per-core flop costs (>2 ms) for further work. Process
startup measured at ~0.5 ms (`cfabric --version`, exec+ld+init;
~1.2 ms for a trivial `-c` compile), i.e. ~0.35 s over 700 TUs
serially — fork-based workers to save startup alone are not
worthwhile; batch workers only pay if they share parsed header
state. Fork-template workers (template = forced-include prefix
processed once, fork per TU) were evaluated and rejected:
templates are per flag-signature (~382 directories, <2 TUs
each), so an ~80 ms template build per signature does not
amortize against ~35 ms/TU of forced-prefix lex+synth saved.
Full in-process batch workers sharing header registries across
TUs remain the principled option but need the synth state-reset
audit (snapshot/truncate of append-only registries) that sank
the earlier prototype; that is a dedicated follow-up, gated by
byte-identity of all objects vs single-TU compiles. Stage 2a
plumbing has landed: `cfabric --batch-jobs <file>` (TSV lines
`<src>\t<out>\t<flags...>`) compiles each job in a forked child
running the full CLI parser; the parent never compiles, so
children start pristine and outputs are identical to standalone
invocations by construction (verified on samples; job lines are
read fully before forking -- children inheriting the shared
jobs FILE stream would rewind its offset on exit and re-run
jobs). cfpkg does not use it yet. Stage 2b (template state) has landed in token-append form:
`cfabric --batch-template` (with a dummy empty TU) lexes+synths
the forced-include prefix once, snapshots lexer state (pp
length/lines, token count, line-map and span counts, pp base
pointer), then forks per job from stdin TSV lines
(`<src>\t<out>\t<define...>`). Children append their TU's
preprocessed text and tokens after the template's (macro table,
string pool, counter and line map carry over; per-TU defines
re-applied; forced-line padding preserves fresh-compile line
numbers), skip the registry resets (`cf_reset_ir` /
`reset_synthesis` are bypassed for batch children in favor of
a transient-only reset), and synth from the template token
offset with template func-bodies intact -- so synth-inlining
of header inlines and registration order match fresh compiles.
Verified: 588/588 comparable objects byte-identical in a
654-TU template run (66 harness-flag failures also fail
single-mode). cfpkg originally wired this behind
`CFPKG_BATCH_TEMPLATE=1` (groups by non-`-D` flag signature,
split into ~2x`-j` chunks, missing outputs fall back to the
per-TU pool). Measured effect was roughly neutral, however:
only the forced prefix is shared (a few ms/TU), so `-j1`
compile-tus went 48.95s -> 49.60s with template builds and
chunking overheads included, and `-j32` wall was unchanged
(9.36s vs 9.1s, less total CPU).

Stage 2c has landed on top: general prefix sharing via the
common *leading include*.  cfpkg detects TUs that start with a
single `#include` (only blanks/comments before it) of a header
that resolves through the TU's own `-I` path to a guarded file
(`#ifndef` guard or `#pragma once`), groups by flag signature
plus that header (182 prefix groups covering 449 TUs in the
bootable config), and passes it to the worker as
`--batch-template-include <hdr>`: the parent lexes it into the
template prefix (after the forced includes), the child's own
expansion of the include collapses via the guard, and the extra
line is *not* counted in the child's forced-line padding, so
TU `__LINE__` values match a fresh compile.  Two cfabric fixes
made this sound: the template parent now runs Pass A only
(`cf_synth_program_decls_only`), leaving Pass-B side effects
(retention/prune/callsite counts/param consts/object IR) for
each child to compute fresh over template+TU bodies, and
`find_object_bodies` clears `fb->reachable` at entry (a no-op
for fresh compiles; inherited template bodies otherwise kept
the parent's retention marks).  Children synthesize bodies
from range 0 again -- lex+Pass-A of the prefix is the saving,
Pass B is intentionally redone for identity.  Verified:
758 objects byte-identical to per-TU compiles (only the two
timestamp objects differ), boots clean in both modes.
Measured: `-j1` compile-tus 49.40s -> 44.12s, `-j32` wall
9.12s -> 8.84s (user CPU 70.7s -> 64.0s).  Template batch is
now on by default (`CFPKG_BATCH_TEMPLATE=0` opts out);
second/third leading-include sharing was measured to cover
too few TUs (~100 in subgroups >=4) to generalize further.
A
preprocessed-include cache (per-file pp text + macro-delta replay,
consulted-set agreement, on-disk) was implemented and reverted:
exact-state entries almost never re-hit across TUs because entry
state depends on each TU's include history (guard macros of
headers included earlier in different orders), and the
canonical-segment variant (blank already-seen nested includes on
replay) proved too fragile to validate. `CF_LEX_TRACE=1` splits
lex into preprocess (~82%) vs tokenize (~18%) for future work
there. Two later flop refinements landed on top: lazy
copy-on-write IN->OUT transfer copies (alias until first write;
maple_tree opt 430 ms -> 367 ms) with epoch-tagged
since/slot_wire resets (367 -> 340 ms), and sparse meets over
changed slots/cond keys (bitset-tracked; an earlier attempt at
sparse meets was reverted when copies dominated, this one is
after copies/resets went lazy). Sparse meets were verified
byte-identical across all 768 non-timestamp kernel objects
(full-build md5 comparison). Synth also gained hash indexes
for `record_param_consts` and the empty-body func-body lookup
(were linear scans per call site).

## Open issues

* Several initcalls return with interrupts disabled (the
  `do_one_initcall` WARNING) — the `irqs_disabled()` checks via
  pushf/popf inline asm are suspect, but boots proceed regardless.
* `__cleanup__` on break/continue/goto exits is not yet emitted
  (for-init variables at loop fallthrough and return paths are).
* Plain `%[op]` (no `%c`) symbolic `"i"` operands in replacement
  sections still stage into a register; no kernel site appears to rely
  on it, but it is the same flaw class as the fixed `%c` case.
* Frames are still much larger than GCC's; stack-usage headroom on
  16 KiB thread stacks is thin in deep copy/alloc paths.  PnR spill
  slots are now compacted by liveness interval scheduling (339→81
  slots in `get_page_from_freelist`, frame 3104→1040 bytes), which
  fixed the clean-build guard-page overflow in the page allocator:
  a from-scratch build now boots at 16 KiB stacks to executing
  `/init` (its reboot call reaches the kernel; the marker text is
  lost to an initial-console warning from the test initrd).  Note
  the reproduced config recipe must enable `BLK_DEV_INITRD`,
  `DEVTMPFS(_MOUNT)` and `BINFMT_ELF` explicitly; plain
  allnoconfig+64BIT leaves them off and cannot exec an ELF init.
* **Aggregate ABI**: CF's internal convention passes/returns
  aggregates by reference (address of the caller's object / callee
  frame copy), which is self-consistent among CF objects but not the
  SysV x86-64 ABI (single-eightbyte structs such as `pte_t` travel in
  a register). On x86-64 the callee now copies a struct return into
  the caller's buffer (address in `r10`, see the struct-return bullet
  above) rather than returning a frame pointer, but that is still not
  the SysV `rax` convention: mixed CF/GNU object linking breaks
  wherever a struct-by-value signature crosses (`pte_mkwrite`,
  `set_pte_vaddr`, `ptep_set_access_flags`, …), which also limits
  object-substitution debugging. Embed/JIT boundaries already go
  through generated ABI adapters (`src/embed/abi.c`); hosted-object
  output does not. Implementing SysV eightbyte classification for the
  object backend (integer-class aggregates up to 16 bytes first) is the
  general fix.
* **Cross-TU frontend state**: a second C compile in one process
  produces different code than a fresh process (see the `--c-batch`
  experiment above). The state that survives `cf_reset_ir` /
  `reset_synthesis` and changes synth-inline/prune decisions needs
  identification before any in-process multi-TU mode is safe.
* **objtool / IBT**: the test config has `CONFIG_OBJTOOL=y` and
  `CONFIG_X86_KERNEL_IBT=y`, but `cfpkg` never invokes `objtool`, so
  endbr validation/sealing, `static_call`/retpoline/noinstr checks and
  `.orc_unwind` generation are skipped, and the pipeline does not pass
  `-fcf-protection=branch`. `CONFIG_UNWINDER_FRAME_POINTER=y` is
  selected, so frame-pointer unwinding works and the kernel boots under
  QEMU; booting on a CPU with CET IBT enforcement would need the endbr
  seal pass. The sorttable pass is also skipped.
* **`cfpkg kernel linux build` gaps**: objtool is not yet run (see the
  objtool/IBT item above), the sorttable pass is skipped, kallsyms
  uses identity tokens instead of compressed tokens (larger image,
  same semantics; deferred -- the kallsyms-passes phase is 0.4 s),
  gzip emits fixed-Huffman DEFLATE (~4.8 MB bzImage), only x86_64
  configs are supported, and a non-empty `CONFIG_INITRAMFS_SOURCE` is
  rejected. The setup C objects are now built by cfabric with `-m16`
  and fit the real-mode limit (`_end = 0x7f90` POSIX-hosted, `0x7fc0`
  Windows-hosted), so the build has no external gcc/ld dependency; see
  "Building without Kbuild" above.

## Licensing note

The binutils/GAS testsuite
(`gas/testsuite/gas/i386/x86_64.s/.d` etc.) was consulted as a
behavioral reference for encodings (e.g. `movabs` to `%r8` is
`49 b8 …`). Binutils is GPL and CFabric is MIT: no test files or code
were copied into this tree — only ISA encoding facts, with our own
regression tests written from them.
