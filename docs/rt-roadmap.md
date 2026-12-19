# Runtime roadmap

This file is **intent**. [`rt-runtime.md`](rt-runtime.md) is the **record**: what
a capability is, what ships, and what it costs. Read that first if you want to
know what the compiler does today; read this if you want to know what it is
supposed to do next, and what has to be true before anyone calls it done.

Two rules govern this file:

- **Nothing is done by assertion.** A phase is complete only when it passes the
  gate below, with numbers a reader can reproduce from a named test.
- **A claim with no test behind it is marked unmeasured.** This document may say
  "unscheduled" or "not measured"; it may not say "fast" or "small".

## The gate

Every runtime port — one capability, one language runtime, a scheduler — is held
to the same six checks. They exist because Phase D found three defects that were
invisible natively and two that appeared only under simulation or synthesis. A
path that finds nothing is not a path that is clean; it is a path that is not
looking hard enough, and that needs its own explanation.

1. **Two paths, one corpus.** Identical stdout, exit code and diagnostics under
   `--rt=embedded` and `--rt=synth` for every program in the corpus, including
   the error cases. Not "equivalent output" — identical.
2. **The synthesized path carries no library.** No archive staged, no `-l` on
   the link line, and a call to something not yet ported **fails loudly with its
   name**. A partial port is legible, never silently satisfied by the old
   implementation.
3. **A number, not an adjective.** Bytes of runtime in the image before and
   after, compile-time delta, and LUTs/BRAM from Yosys wherever the capability
   has an RTL form. The precedent is the channel: 280 LUTs and 2 BRAMs, because
   `tests/backends/fpga/test_fifo.py` measures them.
4. **The reserved namespace survives.** An unknown `cfrt_*` name is still a
   compile error naming `--rt-list`, and a capability with no RTL form requested
   by a Verilog kernel is still a diagnostic rather than a miscompile. Adding a
   language must not weaken either.
5. **Determinism.** Same source in, byte-identical netlist out. `make test-rt`
   already asserts this for the catalog; a ported runtime inherits the
   requirement.
6. **A stated defect budget.** What the new path found, or why finding nothing is
   plausible. A port that reports "clean" without saying what it exercised has
   not been verified.

## What ships today

| Capability | Form | Native | RTL | Cost |
| :--- | :--- | :---: | :---: | :--- |
| `cfrt_crc32`, `cfrt_sat_add_i16` | `INLINE` | ✅ | ✅ | nodes in the caller |
| `cfrt_ring_*`, `cfrt_pool_*`, `cfrt_pool8_alloc`, `cfrt_block_copy8`, `cfrt_block_fill8` | `INLINE` | ✅ | ✅ | caller's array |
| `cfrt_fifo_*` | `PORT` | ✅ SPSC | ✅ module | 280 LUTs / 2 BRAM (depth 16) |
| `cfrt_actor_*` | `PORT` + `LOWERED` | ✅ SPSC | ✅ same channel | 311 LUTs / 2 BRAM (one mailbox) |
| `cfrt_sched_next`, `cfrt_actor_next` | `LOWERED` | ✅ | ✅ | shared scheduler body |
| `cfrt_lisp_compile`, `cfrt_lisp_captures` | `CORE` | ✅ JIT, in-process `--exe`, `--link` | — | see `rt-runtime.md` |
| `cfrt_lisp_vm`, `cfrt_lisp_vm_capture` | `LOWERED` | ✅ | ✅ | see `rt-runtime.md` area table |
| `cfrt_mix32` | `CORE` | ✅ JIT, in-process `--exe`, `--link` | — | 96 B, no archive |
| `cfrt_gc_*`, `cfrt_fiber_*`, `cfrt_omap_*`, `cfrt_utf8_*`/`cfrt_str_*`, `cfrt_ic_*` | `CORE` | ✅ JIT, in-process `--exe`, `--link` | — | group-selected shared runtimes |
| `cfrt_ts_*` (26) | `CORE` | ✅ JIT, in-process `--exe`, `--link` | — | 17,816 B, 4.7 ms |
| `cfrt_lisp_init`, `cfrt_lisp_eval`, `cfrt_lisp_to_int`, `cfrt_lisp_print` | `CORE` | ✅ JIT, in-process `--exe`, `--link` | — | see `rt-runtime.md` |

The `INLINE`, `PORT` and `LOWERED` rows are netlist nodes or lowered C bodies:
one body, every backend. That is the property [`rt-runtime.md`](rt-runtime.md)
defends. The `CORE` rows are the native-only escape hatch for runtimes with
allocation, parsing, callbacks or hash tables; `tools/gen_core_unit.py` turns
their ordinary C sources into committed `.inc` units, and `make test-rt` checks
the generated files are current.

## Phase E — `RT_CORE`, and the TypeScript port

### Why `CORE` exists at all

The TypeScript runtime **was 821 lines of C** (`ts_runtime.c` 499,
`ts_json.c` 322). It allocates, reference-counts, and builds hash tables. None of
that is expressible as behavior the netlist can carry, so it became the reason
`CORE` exists: it reaches a program as catalog text the compiler compiles, with
no archive and no resolver (E5c, below).

`CORE` is the third realization: **the catalog supplies C source, the compiler
compiles it with its own frontend, and the result is linked into the same
image.** It is the path for runtimes that are too large and too pointer-shaped to
be nodes.

### The rule that keeps it safe

> A capability that a hardware kernel can call must be `INLINE` or `PORT`.
> `CORE` is for what has no circuit: reference counting, hash tables, parsing.

This is not a style preference. `CORE` is **native-only by definition** — it
produces machine code and a link step, neither of which exists on `--verilog`. If
`cfrt_pool` were ever "simplified" into a `CORE` capability, the arena would
vanish from every HLS kernel that uses it, silently. The frontend already knows
the kind at parse time (`cf_rt_cap_kind()`); the rule is enforced by check 4 of
the gate.

It also reconciles `CORE` with "Why netlist, not generated C" in
[`rt-runtime.md`](rt-runtime.md). That section's three objections — a second TU,
a second pipeline run, a link step — are real. For `CORE` they are the **price**,
paid deliberately for functionality the netlist cannot express, and paid only on
targets where a link step exists.

### State of the mechanism

`CF_RT_KIND_CORE` is implemented in `src/ir/rt_caps.c` and hosted by
`src/rt_core.c`. Nontrivial runtimes are authored as C under `src/runtime/`
(GC, fiber, ordered map, UTF-8/string, inline cache, Lisp) and generated into
committed `.inc` units by `tools/gen_core_unit.py`; `make test-rt` checks those
units for staleness. A program can name a CORE capability directly (`cfrt_mix32`)
or a frontend can select a whole group with `cf_rt_core_group_text()` /
`cf_rt_core_groups_text()`; hosted links can prune a group to the referenced
helpers and their transitive dependencies with `cf_rt_core_symbols_text()`.

The three binding paths are live:

| Step | Implementation |
| :--- | :--- |
| Source text → code | the compiler's C frontend compiles the selected catalog text into the JIT slab, object model or fused translation unit |
| Bind name → address | `cf_add_symbol()` for the JIT; in-process image/object merge for supported `--exe` targets; relocation resolution for `--link` |
| Object → link set | supported hosted `--exe` targets capture and merge program + CORE in-process (or fuse CORE C source on x64), with `--linker=system` and unsupported shapes falling back to `cf_rt_core.o` on the external `cc` line |

`-c` refuses general CORE units because one object is one unit; Wren-native `-c`
is the documented exception that emits an object referencing its selected CORE
symbols so the caller can link the matching CORE object.

### Slices

| Slice | Work | Acceptance |
| :--- | :--- | :--- |
| **E1** ✅ | `CORE` capability carrying C source, compiled into the slab by the compiler's own frontend and bound by address. Proven on `cfrt_mix32`. | Bound in the host JIT, with a trace line and values checked against a Python reference (`make test-rt`). **Not** `--exe`: see E1b. |
| **E1b** ✅ | Bind a CORE unit where the host toolchain links (`--exe`) and in the multi-TU `--link` path, which resolves through its own symbol table. | `--exe` links two compiler-emitted objects with no archive and no `-l`; `--link` resolves the unit as one more TU. Both added to `make test-rt`. `-c` stays refused: one object is one unit. |
| **E2** ✅ | `--rt=embedded\|synth` (embedded default); port `__cf_ts_*` string retain/release. | TS suite green on both paths; the ported unit is **100 bytes** for 8 lines of runtime, against the 110,088-byte embedded archive it has not yet replaced. |
| **E3** ✅ | Boxed `CfTsAny` constructors and the number/bool paths. | 6 more helpers; the unit is **720 bytes** for 8 of them, and every example's stdout, status and diagnostics match through both modes. |
| **E4** ✅ | Collections (`CfTsCollection`, reference-counted). | 7 more helpers (`any_retain`, `string_equal`, `any_array`, `any_object`, `array_push`, `any_release`, `object_set`); **15 helpers, 3312 bytes**. |
| **E5a** ✅ | The string side: allocation, the joiner, and a formatter with no ryu. | 5 more helpers (**20, 6976 bytes**); every example and the pinned number spellings match through both modes. |
| **E5b** ✅ | The value protocol: `box_owned_string`, `add` (concatenation and numeric), strict `equal`, `get` (property, `length`, indexing). | 4 helpers (**24, 8720 bytes**); property reads, indexing and the null-read diagnostic match through both modes. |
| **E5c** ✅ | The two logging helpers and JSON (`ts_json.c`), then the archive and its resolver leave the build. | Gate check 2 end to end: **26 capabilities, 17,816 bytes, 4.7 ms**; no archive staged, no `-l`, `--exe` links two compiler-emitted objects, `--link` compiles the unit as a TU, `-c` refuses by design. |

### State of E1

The mechanism landed in the host JIT and is measured, not asserted:
`cfrt_mix32` — 5 lines of C in the catalog — compiles to **96 bytes** of
machine code, registers itself with `cf_add_symbol()`, and the resolver consults
that table before libc. There is no archive, no `-l`, and no resolver entry
anywhere in the compiler; `CF_RT_CORE_TRACE=1` prints the binding, and
`make test-rt` compares the values with an independent Python reference (16/16,
including a case that asserts `--verilog` and `-c` refuse the call by name).

`--exe` was in E1's original acceptance and moved to E1b on contact with the
tree; it landed there. The unit becomes `cf_rt_core.o`, a second object emitted
by the same frontend, and the host linker binds it — which is where check 2 of
the gate is finally observable: `cc program.o cf_rt_core.o`, no archive, no `-l`.
`--link` needed no new mechanism at all, only the decision to compile the unit
last: its references are already relocations, so the finalizer resolves it with
everything else.

`-c` keeps refusing, and that is not a gap to close: one object is one unit, and
a CORE capability is a second one. A build that needs both writes two objects
and links them, which is exactly what `--exe` does.

### State of E2

`--rt=synth` is in and the first TypeScript helpers are ported: string
`retain`/`release`, 8 lines of `ts_runtime.c`, compiled to a 100-byte unit that
is bound ahead of the program. `make test-ts` runs `strings.ts`, `json.ts` and
`numbers.ts` through both modes and requires identical bytes, so the A/B exists
from the first slice rather than at the end.

Two things that only showed up in contact:

- **A group needs a prelude.** Every capability's source must stand alone, so
  both helpers carried the `CfTsString` typedef and the concatenated unit failed
  with a duplicate typedef — reported through a longjmp into the caller's frame,
  which is how the compiler segfaulted instead of printing. The unit now gets a
  per-group prelude once, and a CORE unit that fails to compile restores the
  caller's frame and dies with a diagnostic rather than unwinding into it.
- **A partial port cannot coexist with a static archive outside the JIT.** The
  archive defines the same symbols, so `cc program.o cf_rt_core.o libcf_ts_runtime.a`
  reports duplicates. In the JIT the bound symbol simply shadows the resolver,
  so partial synthesis works there; `--rt=synth` therefore refuses `--exe` and
  `--link` until the archive is gone (E5). This is why the gate's "no library"
  check is last: it cannot be true while an archive is still in the link.

### State of E3

The boxed constructors, the typed boundaries and truthiness are ported, so a
`--rt=synth` program can create and inspect values without touching the archive
for any of those. Eight helpers now compile to 720 bytes.

The unit is compiled **without headers**, so the layouts (`CfTsString`,
`CfTsAny`, the tag enum) and the libc prototypes it uses are catalog text — a
contract with `ts_value.h` that nothing enforces at compile time. The A/B is the
enforcement: every example, both modes, identical stdout, status and
diagnostics. That caught nothing this slice, which is worth saying plainly: the
layout and the ported semantics agreed first time, and the boundary test proves
the message and the exit status are the archive's.

The remaining drift risk is the coupling itself — one field added to `CfTsAny`
would silently shift every offset the unit uses. E4 (collections) touches
`CfTsCollection` and `CfTsProperty`, which makes the prelude bigger; if the
prelude grows past a screen, it should be generated from the headers at build
time rather than maintained as text. That is the decision to take at E4, not
later.

### State of E4

The collection cluster is ported: create an array or object, append, set a
property, release — all reference-counted, with the same FNV lookup table and
the same `array_index` rule as the archive. A `--rt=synth` program can now build
the data `JSON.stringify` walks; only the JSON reader/writer and the string
formatter (`any_get`, `join_parts`) still come from the archive, which is E5.

**The prelude is now generated.** E4 added two structs and a layout that would
have been the fourth hand-mirrored copy, so the decision the roadmap deferred to
this slice was taken here: `tools/gen_ts_core_prelude.py` derives the layout text
from `ts_runtime.h` and `ts_value.h`, the result is committed as
`src/ir/ts_core_prelude.inc`, and `make test-rt` regenerates and compares it. No
build-system change: every build (Makefile, meson, `build_x64`) sees the same
bytes, and a stale file is a test failure with the command to fix it.

That leaves the behaviour check doing what it should — proving the ported
semantics match — instead of doubling as a layout assertion.

### State of E5a

The string side is ported: allocation, the part joiner, and
`cf_ts_format_number`. The last one is the slice's real finding — it used **ryu**
for shortest round-trip digits, and a CORE unit cannot link a library. The ported
version raises `%.*e` precision until `strtod` returns the same double (at most
17 attempts) and then applies the archive's own ECMAScript formatting tail, so
the digits are the shortest that round-trip and the spelling rules are unchanged.
`make test-ts` pins the values where that decision is visible, including
`1.7976931348623157e+308` and `2.220446049250313e-16`.

That leaves E5b as the last slice: `any_add`, `any_equal`, `any_get`, the log
helpers and the 322 lines of JSON. Only then can the archive go, and only then
does the gate's "no library" check become observable end to end.

### State of E5b

The value protocol is ported, and the property lookup moved into the prelude so
`object_set` and `get` share one implementation instead of two copies. Twenty-four
helpers, 8720 bytes. Only four names remain in the resolver table: the two JSON
entry points and the two logging ones.

Interoperability is now the normal case rather than the edge: under `--rt=synth`
a program's `JSON.parse` still comes from the archive while the property read on
the result comes from the unit, and the A/B agrees on the value and on the
diagnostic (`cannot read a property of null or undefined`).

E5c has one design question waiting in it, found by reading rather than by
failing: `ts_json.c` parses numbers with `strtod_l` and a C locale created by
`newlocale`, because a program's locale could otherwise use a comma as the
decimal separator. A CORE unit cannot link that decision away, so E5c has to
choose — declare the locale entry points and their platform masks in the prelude,
or parse the number into a canonical spelling and use plain `strtod` (which is
the C locale unless the program calls `setlocale`, and the TypeScript runtime
never does). The second is smaller and has a test: the JSON corpus already pins
`1.25e-2` and `5e-324`.

### State of E5c — the archive is gone

`cfabric` no longer carries a TypeScript runtime: no `libcf_ts_runtime.a`, no
`cf_ts_runtime.inc`, no `cf_ts_resolve_runtime()`, no `CF_RUNTIME_TS`. What is
left is 26 capabilities (17,816 bytes, 4.7 ms to compile) that reach the JIT by
address, `--exe` through the in-process hosted linker (or a second object on the
system-linker fallback), and `--link` as one more translation unit.
`ts_runtime.c` and the vendored ryu are deleted; `ts_json.c` remains as the
generator's input, and the headers remain as the layouts the prelude is derived
from. `-c` refuses, because one object is one unit.

Three defects were found by the port, all invisible in the archive:

- **`? :` skipped the integer promotions** (`c_synth_expr.inc`): the branching
  form stored the true arm at its own narrow type, so
  `at < n ? table[at] : -1` returned 65535 instead of -1 with a `uint16_t`
  table. Pinned by `tests/programs/51_ternary_integer_promotion.c`.
- **A unit cannot name `stdout`** on Mach-O (it is `__stdoutp`, through a
  `<stdio.h>` macro). Output went to `fflush(0)` + fd 1 instead.
- **The multi-input link compiled the unit in executable mode**, which emits an
  absolute-address layout; it has to be a relocatable object on the link line.

The gate's check 2 is now measurable and measured: the `--exe` path links
`program.o` and `cf_rt_core.o` with no archive and no `-l`.

### Preconditions, decided here so E1 does not stall

- **Naming.** `__cf_ts_*` is a linker detail, not the contract; the contract is
  `cfrt_`. The emitter is renamed to `cfrt_ts_*` and `__cf_ts_*` survives as an
  alias while the port is incremental. One contract, no flag day.
- **The metric.** "Runtime bytes" means: the 110,088-byte embedded `.inc` plus
  the staged archive, against the synthesized TU's object size; and, per target,
  the `--exe` image delta and the JIT's emitted text length. Whichever numbers
  are reported, the test that produced them is named.
- **Path coverage.** The only path where an archive is staged is the AOT one
  (`--exe`); the JIT never touches it. `make test-rt` now builds and runs an
  `--exe` program unconditionally (when a host `cc` exists), so check 2 has a
  witness on every host. The TS suite's own `--exe` blocks are still guarded by
  `platform.machine()`, and E2 must lift that for the A/B to count.
- **The flag.** `--rt-list` already exists and prints the catalog; `--rt=` does
  not exist. The new flag takes that name, and the help text must separate "list
  the catalog" from "choose how capabilities are realized".
- **The symbol ceiling.** `MAX_USER_SYMS` is 256. Adequate for TypeScript's ~25
  helpers; it is a hard limit for a language runtime, and E1 should either raise
  it or record it as one.

### What E deletes

Not just the `.inc`: the resolver table in `ts_runtime.c` (25 entries), the
`CF_RUNTIME_TS` staging branches in `src/main.c`, and the `install` rule that
copies the archive, with its meson counterpart. E5 is only done when
`grep -r cf_ts_runtime.a` finds nothing but the changelog.

## Phase F — Lisp

**Started, as a runtime.** A Lisp runtime in the catalog (`cfrt_lisp_*`), called
from C, not a `--lang=lisp` frontend: a frontend is a language project and this
is the cheapest test of whether a runtime can be *authored* as catalog text.

That test already changed one thing. Hand-escaping C into `rt_caps.c` is how the
TypeScript port started and it is not workable at this size, so the Lisp runtime
is written as ordinary C in `src/runtime/lisp/lisp_core.c` and generated into the
unit by `tools/gen_core_unit.py` (committed, with a staleness test, the same
shape as the JSON and prelude generators).

The representation is the other decision, and it follows from a measured fact:
`cfrt_pool_alloc` rounds to **4 bytes** (data at offset 12), so pointer tagging
is impossible. Values are therefore 32-bit tagged words — fixnum, cons index,
symbol id, nil/true — over a caller-declared cell array (`heap[0]` capacity,
`heap[1]` used, then car/cdr pairs). No pointers, no libc, no allocation: the
whole runtime is integer arithmetic over the caller's words, which is what keeps
a synthesizable evaluator open.

The subset is deliberate: integers, `+ - * <`, `if`, `quote`, `define` and
`lambda`, with an association-list environment, closures (a cons of environment
and `(params . body)`) and recursion. Everything lives in the caller's heap, so
cells accumulate across forms and `cfrt_lisp_init` is the reset point; that is
the arena lifetime the pool was written for, applied per form.

User symbols are heap cells holding their name as a character list, compared
structurally: no interning table, no state outside the caller's cells. That cost
two bugs to get right — an unknown name hashed to the same fixed id as every
other unknown name, which made `(addz 1)` return 2 — and it is the design a
printer and a synthesizable evaluator both need.

A printer followed: `cfrt_lisp_print` formats into the caller's buffer rather
than writing, so the unit stays freestanding and the caller owns output.

**The synthesis question is answered, in the shape of a bytecode VM.** A
tree-walk recurses, an FSMD cannot, so the hardware evaluator is a program
counter, a stack array and jumps (`NUM/ADD/SUB/MUL/LT/JZ/JMP/HALT`), written in
the HLS-safe C subset and compiled with `--verilog`. `make test-rt` checked it
against the CORE runtime and against itself natively — six expressions, `if`
included, **2,529 LUTs and 0 BRAM** (the measurement as it stood before the
capability existed). The arrays are small enough that Yosys maps them to LUTs; a
larger program would infer BRAM.

It was a **program** at the time, not a capability, and that was the finding:
there was no route from a C body to a netlist core. 1.6.0 built it —
`CF_RT_KIND_LOWERED` appends a body to the program's translation unit before it
is lexed, so the frontend compiles it into ordinary cores and the same body
reaches native and RTL. `cfrt_lisp_vm` is the first one: identical answers on
three implementations (CORE Lisp, lowered native, lowered Verilator), 2,586
LUTs, 0 BRAM.

The chain closed with `cfrt_lisp_compile`: reading needs text and recursion, so
the reader and compiler stay on the host (`CORE`) while the evaluator is the
circuit (`LOWERED`). A program now writes source in, bytecode out, and evaluates
on hardware.

**Then the evaluator learned to call.** Opcodes 8–11 are `LOAD`, `STORE`, `CALL`
and `RET`: a frame pointer, a return stack, and slots that name either a call's
parameters or a program global. The compiler learned what a program needs — a
sequence of forms, `define` of a lambda into a global slot with a jump over the
body, parameters as frame slots, calls by address with a compile-time arity
check. `(fact 5)` is 120 and `(fib 8)` is 21 in Verilator, from source; closures
stay out and the `CORE` evaluator stays the oracle. Bounds are static (4
parameters, 16 globals, call depth 8, 16 values), the ISA is one header inlined
into both runtimes by the generator, and the cost is **3,520 LUTs and 0 BRAM**
against 2,586 for the expression evaluator.

`let` and `set!` then cost nothing at all: a binding is a frame slot the
compiler allocates, assignment is a `STORE` and the `LOAD` that gives the
expression a value, and widening the frame to eight slots to give `let` room
measured one LUT.

Functions became values the same way — the compiler's work, not the machine's. A
function's name is its index, and a call through a parameter dispatches on it,
one test per candidate of the right arity with a direct call in each arm.
`(twice sq 3)` is 81 on the circuit with no indirect call in the emitter and no
tagged words in the void. What was left was capture, and it became a second
capability rather than a tax: a lambda that closes over a frame selects a tagged
dialect with a 16-word environment, while a program that never captures keeps the
untagged machine. The compiler reports the choice with `cfrt_lisp_captures` and
the frontend calls `cfrt_lisp_vm_capture` only when it has to.

The join happened next: cfabric now reads `.lisp` directly. The reader and
compiler run inside the compiler, at compile time, and emit the words as a
generated C program whose only runtime dependency is `cfrt_lisp_vm` (or
`cfrt_lisp_vm_capture`); the capability scan appends the LOWERED body, so
`cfabric -o fact fact.lisp` and `cfabric --verilog --tb fact.lisp` are the same
program. `(fact 5)` is 120 on the
host and `RESULT=120` in Verilator, and the frontend added no hardware. A form
outside the bytecode subset is now a diagnostic that names the form and its
line, not a zero.

The price is measured too. `make rt-area` synthesizes one complete kernel per
capability and prints the table in [`rt-runtime.md`](rt-runtime.md), now for both
iCE40 and the Mimas V2's XC6SLX9: the base VM is 4,623 LUTs and 4 BRAM for a
two-word program (4,692 LUTs and 4 BRAM for `(fib 8)`), and 6,544 LUTs and 4 BRAM
for the capture machine on two live closures — against 103 for an empty harness
and 90 for the scheduler on iCE40 (2,339 LX9 LUTs over empty for the base VM,
3,049 for capture). The base fits a 5k iCE40 part again and the LX9's 5,720 LUTs
with room to spare; capture belongs on the LX9 or an 8k iCE40. That is the
number to read before deciding that the next language feature belongs in the
interpreter rather than in the compiler.

**Recursion left the VM fallback.** On RTL a recursive Lisp program now lowers
to one core with an explicit activation-record stack in local BRAM: `fp`, the
value stack in fixed record slots, call push/jump, return pop/dispatch and
tail-call frame reuse. `fact 10`, `fib 8`, mutual recursion, a 1000-iteration
tail loop and `rule110` match native and the VM in Verilator with no
`cfrt_lisp_vm` module. Swift recursive functions use a synchronous explicit
call stack in the Verilog backend (saving flop slots and live cross-block wires,
with a return-id dispatcher), so recursive Swift also reaches RTL without a
VM; mutual recursion is merged per SCC into one synthetic core with per-entry
wrappers and the same explicit stack. The Swift S2 frontend adds `switch`,
enums (including payload cases), optionals with optional switch and nested
payload patterns, flattened structs, tuples with destructuring assignment,
multi-clause `if`/`while let` conditions, `.some(...)`/`.none` optional
constructors, short-circuit `&&`/`||`, distinct `Bool` semantics, non-scalar
`print`, S4a reference classes with a bounded global object arena, S4b/S4c/S4d
class/struct/enum protocol conformers with tag dispatch, mutating value methods,
protocol properties and protocol-extension default methods, S6a/S6b/S6c/S6d/S6e/
S6f bounded `[Int]` arrays with parameters, returns, ranges, slices, `inout`
element mutation, whole-array replacement and dynamic members/methods,
S7a/S7b/S7c/S7d/S7e ASCII `String` values with concatenation, comparison,
prefix/suffix queries, substring search, ASCII case conversion, replacement,
string `+=`, printing, free-function parameters/returns, interpolation and
`String(Int)`, and S8a monomorphized generic free functions with inferred type
arguments,
recursive/generic-calling-generic instances and a 64-instance cap, and S8b
generic methods on concrete structs, enums and classes, and S8c monomorphized
generic structs/classes/enums, S8d protocol constraints and associated
types, S9a/S9b String and array method parameters/returns, S10a/S10b
stored String/array fields, enum payloads and protocol properties, and
S11a/S11b optional String/array values, generic completeness, S12a/S12b
nested optional aggregates/mutable field lvalues, S13a generic initializers
and S13b generic protocol requirements/defaults, compared against `swiftc -O`.

Division is the first feature that cost real hardware — about 800 LUTs for the
divider, paid by every program because the opcodes live in the interpreter — and
the first that found a defect in the emitter underneath it: the width of a
product was the width of its widest operand, so a small folded computation came
back as a negative number. That is fixed, with two kernels covering it, and the
record of *how* it was found is in [`rt-runtime.md`](rt-runtime.md) — including
the first diagnosis, which was wrong. Values are fixnums, so the comparison and
the division are signed, and division by zero is defined as zero rather than
inherited from whatever the hardware does. What the machine still does not do is
mutation through a captured binding (`set!` on a captured name is reported), and
quoted data is still just numbers; both are outside the subset rather than a
silent zero.

The language phase is complete in the sense that matters: a Lisp *program* runs
natively and on a circuit from one body in the catalog, and the evidence is a
three-way differential over twenty-four cases and a synthesis number. The
Swift mutual-recursion SCC forms are measured too: `even`/`odd` is 2,557 LUTs
and 8 BRAM on iCE40 (1,936 LUTs / 4 RAMB on LX9), and the non-tail pair with
live locals is 1,928 LUTs and 8 BRAM (1,506 / 2 on LX9), in
[`rt-runtime.md`](rt-runtime.md).

Two backend bugs surfaced the moment the VM grew past the inlining budget, and
both were older than this phase. A module-level call never drove its instance's
argument ports, so a callee too large to inline ran on zeroes; and every core's
frame started at offset zero in the shared memory, so a callee wrote over its
caller's arrays — a global array beside a local array aliased in one function
too. Both are fixed (the second by giving each core a region above the data
segment, a constant add), and the reason they were invisible is the reason to
distrust a code generator that is only ever shown small callees: inlining hid
them. A hardware target is not verified until something too big to inline has
run through it.

## Phase G — Actors

Runtime first, then Swift syntax. The natural landing is one FSMD per actor,
message passing over `RT_PORT` channels, no shared memory — which is exactly what
the channel rules in [`rt-runtime.md`](rt-runtime.md) already force: kernels take
no parameters, use no external memory, and loop a known count.

Both halves of the old blocker are gone. **Fan-in** is a mechanism (1.5.0): a
channel takes up to four producers, the RTL arbiter grants one writer per cycle
with rotating priority, and a producer that loses sees `full` and retries.
**Fan-out** turned out not to need one: a subscriber gets its own channel and the
producer writes each, so the delivery guarantee is the storage and backpressure
is per subscriber — 507 LUTs and 4 BRAM for a two-subscriber pair, verified
natively and in Verilator. The **scheduler** landed as `cfrt_sched_next` — the
decision, round-robin over a readiness mask, with the queues themselves as the
bookkeeping.

| Slice | Work | Acceptance |
| :--- | :--- | :--- |
| **S5a** ✅ | Runtime-first actor layer: `cfrt_actor_init/send/recv/ready/next` over the existing channel ports and lowered scheduler body. | `tests/backends/fpga/test_actor.py` runs backpressure and stateful round-robin scheduling natively and in Verilator (**8256** and **88802508**), checks one `cf_fifo_*` module per mailbox with no duplicate BRAM, and `make test-rt` checks mailbox edges plus both scheduler spellings sharing one lowered body. One-mailbox design: 311 LUTs / 2 BRAM; three actors + scheduler: 1,472 LUTs / 6 BRAM on iCE40. |
| **S5b** ✅ | Swift `actor` syntax lowered onto S5a: stored state, `init`, actor-isolated methods, serialized mailbox calls, state retained across messages. | `test_swift` compares actor state/init/mailboxes with `swiftc -O` when installed and runs native plus Verilator actor designs with two-way request/reply mailboxes, a shared dispatcher FSMD, helper calls, negative/large Int payloads and flattened struct/Bool/optional fields. Actor calls are top-level and await is synchronous; fields are isolated, and actor/self-call/protocol/non-Int cases are diagnosed. No preemption, async task spawning or shared-memory access to actor fields. |
| **S5c** ✅ | Multi-instance actors: one mailbox and state slot set per construction site, runtime instance handles with aliases, rotating-cursor ready scan matching `cfrt_actor_next` and a raised Verilog channel bound. | `test_swift` compares independent instances and aliases against `swiftc -O`, runs a two-instance Verilator design (three mailbox channels) plus Yosys synthesis, and diagnoses more than four instances per declaration or eight total. |
| **S5d** ✅ | Queued/nonblocking actor calls: correlated request/reply tokens, an eight-entry main pending table, `async let` and out-of-order `await`, loop-site reuse, and a depth-32 reply mailbox sized for all outstanding replies. | `test_swift` compares queued calls, out-of-order awaits and loop-reused pending sites against `swiftc -O`, runs the same designs natively and in Verilator with request backpressure, and synthesizes the queued actor and loop designs with Yosys. |

S5a's contract is in [`rt-runtime.md`](rt-runtime.md): `send` is nonblocking and
reports `0` when full, `ready` is `count != 0`, and `next` is the same
round-robin policy as `cfrt_sched_next`. The actor calls are aliases, not a
second mailbox implementation: natively they reuse the concurrent channel ring
and in RTL they drive the same `cf_fifo_<name>` ports. The scheduler keeps its
state in the program's own FSMD, so preemption and time slices still need a
stack per actor and nothing needs them yet.

S5b landed the frontend slice: Swift `actor` declarations compile to a shared
`__actor_dispatch` FSMD with flattened per-actor state slots, one
`cf_fifo___cf_sw_actor_<Name>` request mailbox per actor declaration and a reply
mailbox. On RTL `main` and `__actor_dispatch` are pipeline kernels wired by
`cf_top`; natively the dispatcher runs in a pthread so the same mailbox code
matches the circuit. Actor calls `send` the method header and low/high Int
words, wait on `ready`, `recv` the reply, and execute the method case in the
dispatcher, so state persists across messages and no direct cross-actor call is
emitted. The cost premise held: an extra producer does not cost a second BRAM;
the measured mailbox payload is two BRAM per depth-8 channel on iCE40.

S5c lifted the one-instance-per-declaration limit: a discovery pass assigns
each top-level construction site an instance id and mailbox
(`cf_fifo___cf_sw_actor_<Name>_<n>`), actor handles carry that id through
ordinary variables and aliases, and the dispatcher keeps separate flattened
state slots per instance. A rotating cursor scans ready instance mailboxes in
round-robin order (matching `cfrt_actor_next`'s policy) before dispatching the
instance/method case. The Verilog channel bound rose to 16; the Swift subset
caps four instances per declaration and eight total. Native and Verilator
results agree on independent state per instance, aliases and mixed actor types.

S5d made actor calls queueable. Requests now carry `method, token, low/high
args...` and replies echo `token, low/high result`; `main` keeps an eight-entry
pending table and `async let` sends without waiting, while `await` drains the
shared reply mailbox into matching entries until its token arrives. The reply
mailbox is depth 32 so eight pending calls plus a synchronous wait can always
be posted, and the retry loops use branch fallthrough to keep the FSMDs small
enough for synthesis. Re-executing an `async let` site waits for its previous
token, and end-of-scope drains all still-unawaited calls before the dispatcher
stop header. No channel or mailbox was added; only the reply queue depth grew.

S6a/S6b add bounded `[Int]` arrays to the Swift frontend without a new runtime
capability. An array value is a pointer plus live count; literals allocate
fixed per-site storage in the data arena, and `.count`, subscript reads/writes
and value copies lower to ordinary 64-bit memory loads/stores. Free functions
accept arrays by value through a private parameter buffer at entry and return
pointer/count pairs through the aggregate return buffer. RTL synthesizes the
non-actor array designs with the shared memory port; arrays and actors in one
program are rejected because actor kernels are pipeline kernels with no
external-memory bus. Tuple/optional payloads and live slice views remain
outside the slice, while later slices add String/array method parameters and
returns (S9), stored fields/enum payloads and protocol properties (S10). S6c
adds range
expressions, `for-in` over ranges/arrays and
bounded zero-based slice copies; loops lower to the existing branch machinery
and slices reuse the array copy path, so no new runtime capability or memory
model is introduced. S6d adds `inout [Int]` parameters: the callee borrows the
caller's pointer and live count instead of allocating a private parameter
buffer, so element writes are visible to the caller and forwarding the borrow
is just another call. S6f makes whole-array replacement work too: assigning a
new array copies into the caller's storage and returns one live count per inout
parameter in the aggregate return buffer, which the caller writes back into its
own count flops. That reuses the existing return-buffer convention, so no new
capability, port or memory model appears; the growth limit remains the
64-element physical storage. S6e adds the dynamic members and methods on top of
that representation: `isEmpty`/`first`/`last`/`contains` are bounded memory
loops, `append`/`insert`/`remove`/`removeLast`/`removeAll` shift the live range
and update the count slot, and the same S6f write-back carries the new length
out of an inout callee. Appends and inserts are guarded by the 64-element
storage rather than growing it, and empty or out-of-range operations are
guarded no-ops, both documented divergences from Swift.

S7a adds ASCII `String` values without a new runtime capability. A string is a
pointer plus a character count over one-character words, so literals,
concatenation, lexicographic comparison, `count`, `isEmpty` and
`hasPrefix`/`hasSuffix` are bounded memory loops and slot updates like the
array operators; concatenation clamps to the 64-character storage and constant
overflow is a diagnostic. S7b makes strings printable without a capability: a
string print is the same character loop emitting one `putchar` extern call per
byte. Natively that resolves to libc `putchar`; in RTL the backend renders the
call as a simulation-only `$write("%c")` in its state and returns 0 in
hardware, mirroring the existing `printf` contract. Printed text therefore
appears on the simulator's stdout, disappears from synthesis at zero LUT/BRAM
cost, and no port, channel or memory region is added. Numeric prints keep their
`PRINTF=` diagnostic form. S7c lets free functions take and return strings using
the array conventions: private 64-character parameter copies at entry, pointer
plus count through the aggregate return buffer, and a caller-side copy into
per-call-site storage so repeated calls keep distinct values. Methods,
interpolation and Unicode remain outside the slice, and no runtime capability
was added.

S7d adds string interpolation and `String(Int)` with no new capability: integer
formatting writes decimal digits backwards into a 64-character buffer using the
existing unsigned divide/modulo ops, and interpolation concatenates literal
chunks with converted expressions through the bounded concat path. The lexer
keeps an interpolated literal as one token so skipped definitions stay in sync
and the parser re-scans its chunks on demand. Programs that format integers pay
only the existing divider hardware; methods and Unicode remained outside that
slice.

S7e adds the bounded string API round: `contains(_:)` substring search, ASCII
`uppercased()`/`lowercased()`, `replacingOccurrences(of:with:)` and string
`+=`. Each is a memory loop over the pointer/count representation, with
replacement scanning left to right without overlaps and clamping to the
64-character storage and `+=` concatenating then copying back into the
variable; no runtime capability or backend change was needed. The replacement
method mirrors Foundation rather than the Swift standard library, so its tests
are native/RTL while the stdlib methods remain in the swiftc oracle.

S8a adds generic free functions without a new runtime capability or backend
change. The first pass records type-parameter names, signature patterns and the
body position; call sites infer type arguments from concrete argument types and
request a memoized monomorphized instance core (at most 64, keyed by generic
function and type vector). Instance bodies are emitted after top-level code by
replaying the saved body with each type parameter mapped to its concrete type,
so existing lowering handles locals, arrays, strings, structs, inout parameters
and return buffers. Type parameters are unconstrained; operations are checked
per instantiation (a permissive divergence from Swift, which would require
constraints), while explicit type arguments, generic types/methods, constraints
and unbound/conflicting inference are diagnosed.

S8b extends the same monomorphization to methods on concrete structs, enums and
classes. The method template records its type parameters, pattern signature and
body position; calls infer type arguments from method arguments, instantiate a
memoized method core and reuse the existing flat receiver+arguments call path,
including mutating struct/enum write-back and aggregate return buffers. Generic
methods on protocols, actors, generic types and explicit method type arguments
remain outside the slice; S9a/S9b later lift the method String/array parameter
and return restrictions.

S8c adds monomorphized generic structs, classes and enums. Pass 1 parses a
typed template skeleton (field/case/method signature patterns) and keeps method
body positions; type applications instantiate concrete type entries with
substituted layouts, enum payloads and methods/init cores. Constructors infer
type arguments from field or init parameters, explicit `Box<Int>(...)` and
`Maybe<Int>.just(...)` forms are accepted, and instance method/init bodies are
emitted after top-level code with the active type-parameter map. Type
arguments containing type parameters, generic methods inside generic types and
recursive generic layouts remain diagnosed; S10a/S10b later remove the
field/payload restriction after substitution and S11b adds generic methods
inside generic types.

S8d adds protocol constraints (`<T: P>`, `T: P & Q`, `where T: P`) and
protocol associated types with explicit conformer `typealias` mappings and
`T.Item` projections (S11b later infers missing aliases from requirements). Constraints are checked against the concrete
instantiation's declared conformances; associated types substitute to the
conformer's alias at instantiation and through protocol requirement validation.
Protocols with associated types are rejected as existential types, and
associated-type inference/equality constraints remain outside the slice; no
runtime witness table or capability is added.

S9a and S9b lift String and `[Int]` parameters/returns on concrete
struct/enum/class methods (including mutating methods and class initializers)
and protocol requirements/defaults/dispatch. Entry code makes private bounded
copies of String/array parameters; returns use the aggregate return buffer and
callers detach each returned value into per-call-site storage. Generic method
and generic type instances may therefore use `T = String` or `T = [Int]`
wherever method parameters/returns allow it, while method `inout` parameters
and actor methods remain restricted; no new runtime capability or backend
feature is added.

S10a and S10b add stored `String`/`[Int]` fields to structs, classes and
generic instances, enum payloads, and protocol String/array properties.
Aggregate field writes/constructions materialize fresh immutable blocks in a
dedicated field arena sized by the live element count; copy operations share
blocks, and field writes replace the pointer/count so old copies keep their
values. Field reads, method calls, returns, protocol get/set dispatch and
`print` (array brackets; quoted strings inside containers) reuse existing
memory lowering. Field element mutation, mutating array methods and String
compound updates on fields are lowered through field-lvalue copy-on-write
blocks (S12b); actor fields and the field arena capacity limit remain.
S12a adds arbitrary nested optional `String`/`[Int]` chains (recursive tags,
copy masks, nested binding/equality); optional aggregate actor fields remain
diagnosed.

S11a adds optional `String`/`[Int]` values with locals, parameters, returns,
methods/protocols, fields/enum payloads, nil binding, `??` and content-aware
optional equality; payload copies use the existing bounded string/array copy
paths while optional fields materialize through the field arena. Optional
aggregate actor fields remain diagnosed. S11b adds generic methods inside
generic types (headers replayed against the concrete enclosing type, then
instantiated like other generic methods), same-type `where` equalities checked
at instantiation, and associated-type inference from conformers' matching
property/method requirement signatures. S12a extends optional aggregates to
nested chains (`String??`, `[Int]??`) with recursive tags/copy masks and
recursive equality. S12b adds field/optional-field String and array lvalues
with field-arena copy-on-write and commit to struct slots/class memory. S13a
adds generic initializers on concrete and generic classes using the existing
generic-method instantiation/replay and class-construction paths; argument
inference and constraint checks are compile-time only. S13b adds generic
protocol requirements and generic extension defaults: existential calls
specialize the requirement signature, then instantiate each conformer's
generic implementation or default per argument vector through existing
protocol tag dispatch and boxed/class/value receiver conventions.
No runtime capability or backend feature is involved.

Phase 2 adds shared bounded memory primitives instead of new language syntax:
`cfrt_pool8_alloc` owns bounded 8-byte-aligned word arenas, and
`cfrt_block_copy8` / `cfrt_block_fill8` are shared helper cores for bounded
64-bit word copies/fills. Existing `cfrt_pool_*` keeps its four-byte ABI. Swift
now uses these helpers for its object/field arenas and dynamic/constant
copies, checks allocation failure through an explicit `OP_BREAKPOINT` path, and
the Verilog backend lowers `OP_BREAKPOINT` to a terminal error state. The
Verilog call-result update loop was de-nested from O(nodes × calls) to linear,
and `tests/performance/rtl_budgets.py` tracks node/line/Verilator/Yosys budgets.
Task 3 splits the Swift frontend into modules without changing the IR, adds a
shared structured micro diagnostic path with source excerpts/caret support, and
adds malformed/mutation fuzzing (`tests/fuzz/fuzz_micro.py`, `make
test-micro-malformed`) exercised under ASan/UBSan. Task 4 moves Swift test
programs into fixture files, splits Swift tests into fast/Verilator/Yosys tiers
with parallel cached jobs, expands Q2 into a multi-program Swift/Lisp/TypeScript
oracle/RTL corpus, and adds native code-size ceilings alongside the RTL
budgets.

Phase 3 closed the initial Swift phase with a clean `-Werror` build, fast and
Q2 conformance gates, sanitizer malformed/fuzz runs, representative
Verilator/Yosys tiers, runtime capability regression, and cross-target smoke
checks. The frozen subset, limits/diagnostics, measured resource costs and
explicit post-phase exclusions are recorded in
[`M10_RELEASE_READINESS.md`](M10_RELEASE_READINESS.md#7-initial-phase-swift-exit-audit-phase-3).

## What would make this plan wrong

Falsifiers, so the plan can be revised rather than defended:

- If compiling a runtime TU in-process costs more than a few milliseconds, `CORE`
  is a build-time step, not an on-demand one, and the "synthesized" framing goes.
- If a `CORE` capability cannot produce a clean diagnostic under `--verilog`, the
  target policy needs a fourth kind instead of reusing the existing one.
- If the TypeScript port needs more than roughly one `CORE` unit per slice, the
  per-capability model is the wrong granularity and `CORE` should be per-language
  from the start.
- If arbitration in G costs a BRAM per additional producer, that phase's cost
  premise fails and the design should be a shared mailbox instead.

## Non-goals

- **No garbage collector.** The pool is reset-based. A tracing collector needs a
  shape the frontend cannot bound, and would put `CORE` in the path of every
  allocation.
- **No dynamic linking.** `CORE` produces code in the image; there is no loader.
- **No shared-queue fan-out.** Subscribers each own a channel and receive every
  message (`rt-runtime.md` shows the pattern); a *work queue* where one message
  goes to exactly one of several consumers has no arbitration yet, and would
  need a success signal the port contract does not have.
- **No promise of syntax.** F and G commit to cost and to a mechanism, not to a
  grammar.
- **No synthesizable `CORE`.** If it needs a circuit, it belongs in the netlist.
