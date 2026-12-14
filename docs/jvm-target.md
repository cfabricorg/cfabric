# JVM target (`--jvm`) — typed stack IR + classfile emitter

Status: **milestone 5 complete** — scalar integer/FP and vectorised C (compiled
as scalar loops), typed-array + shadow-heap memory model, expression fusion and
block-local temp reuse, classfile v52 with a verifier-derived `StackMapTable`,
>64 KiB methods split into single-entry regions of blocks (frames included),
a libc shim (output, formatted output into a buffer and into a runtime format,
strings, memory, math, `strto*`, `qsort`), heap stack frames for
address-taken locals and `alloca`, self tail-call loops, function pointers,
atomics, variadic definitions (including `va_arg` of a struct), computed goto
and the full C formatter. **50/50** differential programs run under `java`
with `clang`-identical stdout, measured against OpenJDK 27, `javac` and
`clang`.

This document is both the plan and the working todo. Numbers are only reported
when they come from a run; the measurement protocol is in
[Measuring against a real JVM](#measuring-against-a-real-jvm).

---

## Why a stack IR

The JVM executes a typed operand stack over a local array. WebAssembly has the
same shape. CFabric already has a wasm emitter that builds stack code inline;
a shared, verified stack IR lets the JVM backend, wasm and a portable
interpreter use one lowering instead of three ad-hoc walkers.

The IR is **locals-first**: the operand stack exists for expression
evaluation, locals hold program values. Emitting "push everything, pop
everything" bytecode is easy and slow; the JVM's operand stack is not a
register file and C2 optimizes far better when values live in locals.

Milestone 3 gives the memory model the same treatment: a global C array whose
every access is a same-width indexed access and whose address never escapes
lives in a Java primitive array, so an element access is one `iaload`/`iastore`
instead of a helper call that assembles the value from bytes. Everything else
stays in the shadow heap.

Milestone 2 refines that into **expression fusion**: a single-use, side-effect
free node in the same basic block is evaluated at its user's position instead
of being stored to a local and reloaded, so a statement compiles to one
postorder expression plus one store. Only the *materialized* values get a
local, and those slots are recycled within a basic block after their last use.

The IR keeps a **CFG** (labels + branches), not structured control flow. The
JVM consumes `goto` directly; a wasm backend would need a stackifier on top.
Structure is a backend concern.

## Architecture

```
C frontend ──► 16-byte netlist (existing)
                  │
                  ▼
        src/ir/stack_lower.c          netlist core ──► StProgram (typed, CFG)
                  │
                  ▼
        src/ir/stack_verify.c         stack depth/type dataflow at every label
                  │
        ┌─────────┴───────────┐
        ▼                     ▼
 src/arch/jvm_classfile.c   (future) wasm / interpreter backends
        │
        ▼
  CFProgram.class  ──► java CFProgram
```

The verifier is load-bearing: its CFG dataflow produces the `StackMapTable`
frames the v52 classfile needs, and it turns lowering bugs into a compiler
diagnostic instead of a `VerifyError` at runtime. It already paid for itself twice during
milestone 1 (a misplaced result and a binary op modelled as unary were caught
as "operand stack is not empty at a return" rather than as wrong answers).

### Stack IR shape

```c
typedef struct {
    uint8_t  op;    /* StOp         */
    uint8_t  type;  /* StType       */
    uint16_t a;     /* local/label/method/kind */
    uint32_t b;     /* const pool index / immediate / aux */
} StIns;            /* 8 bytes */
```

Opcodes: `CONST`, `LOAD`, `STORE`, `POP`, `DUP`, `BIN`, `UN`, `CONV`, `CMP`,
`FCMP`, `LABEL`, `JMP`, `BRZ`, `BRCMP`, `LABEL_ADDR`, `JMP_IND`, `CALL`, `RET`,
`RET_VOID`, `MEM_LD`, `MEM_ST`, `SHL_IMM`/`ASR_IMM`/`LSR_IMM`,
`ARR_BASE`/`ARR_LD`/`ARR_ST`, `FRAME_ADDR`, `CALL_IND`, `INVOKE`,
`VA_AREA`/`VA_LEAVE`/`VA_BASE`, `ALLOCA`.
Types: `I32`, `I64`, `F32`, `F64`, `REF`, `VOID`.

Invariants the verifier enforces:

- the operand stack is **empty** at every label, branch and return;
- every local is definitely assigned before a load and keeps one type (with
  one documented exception: the prologue retypes a parameter's raw 64-bit ABI
  slot into an FP local);
- every branch target resolves inside the same program;
- call arity matches the callee's declared parameters (a variadic callee's
  hidden area pointer included).

## JVM backend decisions

| Topic | Decision | Why |
| :--- | :--- | :--- |
| Classfile version | **52.0 (Java 8)** | A `StackMapTable` derived from the IR verifier's CFG dataflow; the split verifier checks the same local state the IR verifier proved, and v52 is the minimum for `VarHandle` accessors. |
| C ABI | every core → `static long f_<name>(long …)` | One register-class-free ABI. FP values travel as raw bits (`doubleToRawLongBits` / `longBitsToDouble` at the boundary). A variadic core takes a hidden first `long`: a pointer to the caller's 8-byte-slot argument area (see [Variadic ABI](#variadic-abi)). |
| Parameter slots | flip-flop slot *i* is JVM local `2i` | The frontend already places parameters in the first flip-flop slots, so no copy is needed at the ABI boundary. |
| Memory | one `static byte[] H` shadow heap | Addresses are `long` offsets. Globals live at `[0, data_used)`, string literals after it; `__cf_init_globals` runs from `main`, so global initializers need no data blob. |
| Loads/stores | generated helper methods (`cf_ld32`, `cf_st64`, …) | Keeps call-site bytecode small (inlining budget) and does the little-endian assembly in one place. |
| Division | `cf_udiv` / `cf_urem` / `cf_ucmp` helpers | JVM has only signed `long` division; `Long.divideUnsigned` is an intrinsic. |
| Control flow | direct `goto`/`if` for the netlist CFG | JVM allows irreducible control flow; a `tableswitch` is only needed for computed goto (`OP_JMP_IND`), which milestone 5 implements. |
| Code shape | fuse single-use same-block expressions | Removes the `store`/`load` pair per expression; see the M2 delta below. |
| Memory | typed Java arrays where provable, shadow heap otherwise | `?aload`/`?astore` is one opcode in the interpreter and vectorizable under C2; see the M3 delta below. |
| Method size | split into single-entry regions of basic blocks; the public `f_<core>` becomes a `tableswitch` dispatcher | A 64 KiB JVM method cannot be emitted at all. A part is entered at its first instruction, so a label joins a part only when every edge into it is internal; consecutive blocks merge until the budget or such a label. Parts cross only at control transfers, so the cost is paid per boundary (measured below), not per instruction. |
| SIMD | every frontend vectorizer entry point disabled for this target | Scalar lowering only; vectorised C runs as its scalar loop, which is what C2 optimizes. Native `V*` lowering is in the backlog, gated on the netlist actually carrying `V*` ops (see Pending work). |

## Milestones

1. **M1 — scalar pipeline end-to-end.** ✅
   Stack IR + verifier + JVM classfile writer; integer/FP scalar ops, branches,
   direct calls, globals and string-literal memory; `--jvm -o X.class` and a
   `main` wrapper that prints `result=<n>`. *Exit:* `fib`, `sieve`,
   `mandelbrot`, `collatz` run on `java` with results identical to the native
   JIT.
2. **M2 — locals and code shape.**
   Expression-tree scheduling (one temp per expression, not per wire), temp
   reuse from real liveness, basic-block-aware emission. *Exit:* measured gap
   to `javac` shrinks under C1 and the interpreter (see the mode split below —
   C2 already hides code shape).
3. **M3 — memory fast path.** ✅
   Replace the byte-at-a-time shadow heap with `MemorySegment` (Java 22+) or a
   `VarHandle` byte-array view, and pattern-match provably-safe array accesses
   to real Java arrays so C2 drops bounds checks and vectorizes.
   *Landed as*: typed Java arrays for provably-safe globals (the part that is
   fast in the interpreter **and** under C2), with the shadow heap and its byte
   accessors kept for everything else. `VarHandle`/`MemorySegment` need
   classfile 51+/22+, i.e. milestone 4; a `ByteBuffer` view was measured and
   kept as an opt-in (see below).
4. **M4 — verifier upgrade + method splitting.** ✅
   `StackMapTable` emission from the IR verifier (v52), and split >64 KiB
   methods along basic blocks.
   *Landed as*: a block-level local-state fixpoint in the verifier (joins,
   `top`, load checks against the join), a deduplicated frame table published
   at every branch target, `full_frame` entries in the classfile, and a
   size-driven splitter that turns a >64 KiB method into parts exchanging
   their locals through `long[]`/`double[]` state arrays. The M3 branch shape
   for materialised comparisons is kept; the branchless alternative is
   measured and available as `CF_JVM_FLAT_BOOL=1`.
5. **M5 — the rest of C.** ✅
   `STACK_ADDR`/frames (per-thread heap stack), varargs, indirect calls,
   atomics, SIMD-shaped C (compiled as scalar loops), the full libc shim,
   tail-call rewriting, computed goto, `alloca`, `qsort` and split methods
   that carry a frame.
   *Exit met*: every program in the differential corpus matches `clang -O2`
   (50/50), including a self-hosting compiler whose initializer core is
   104 KiB of bytecode and splits in two.
6. **M6 — measurement.** ✅ (first version)
   Harness across native JIT / clang / javac / JVM with `-Xint`, C1-only and
   C2-only modes.

## Todo

### M1 (landed)

- [x] `src/ir/stack_ir.h` — typed instruction, program, opcode/type enums.
- [x] `src/ir/stack_lower.c` — netlist core → `StProgram` (naive one-local-per-wire).
- [x] `src/ir/stack_verify.c` — stack depth/type dataflow, locals check, `max_stack`.
- [x] `src/arch/jvm_classfile.c` — constant pool, methods, `Code`, shadow heap,
      generated `cf_ld*/cf_st*` helpers, `main` wrapper.
- [x] `--jvm` / `--arch=jvm` CLI wiring, `ARCH_JVM` target id.
- [x] Disable the frontend SIMD auto-vectorizer for this target.
- [x] `tests/test_jvm_target.py` + `tests/jvm/*.c` — emit, `javap` sanity,
      run under `java`, compare against the native JIT, plus an extern-call
      diagnostic.
- [x] `bench/jvm/` — `fib`, `sieve`, `mandelbrot`, `collatz`, Java baselines,
      `Harness.java`, `run.py`, `native_timer.h`.
- [x] `make test-jvm` / `make bench-jvm`; the test is in `test-portable`.
- [x] First numbers recorded below.

### M2 (landed)

- [x] Expression fusion: single-use, same-block, side-effect-free nodes are
      evaluated at their user (`st_analyze` + `st_operand`). `MEM_LD` is
      excluded (a store in between could change what it reads), as are the
      `MUX` forms and calls.
- [x] Fusion is depth-limited (16) so a long SSA chain cannot inflate
      `max_stack`.
- [x] `FFLOP_RD` fusion is guarded by a write barrier: the read is only moved
      if no `FFLOP_WR` to the same slot sits between it and its user.
- [x] Temps are allocated only for materialized values, recycled within a
      basic block after the last *materialized* use (the position of the
      fused chain's root), with per-JVM-type free lists so a slot never
      changes type.
- [x] Cross-block values keep their slot for the whole method and are
      zero-initialised; block-local temps are provably stored before use and
      skip the zero-init.
- [x] Shift-by-constant gets its own op (`ST_SHL_IMM`/`ASR`/`LSR`), which
      removes the `ldc2_w`+`l2i` narrowing from every sign/zero extension.
- [x] `--stats` reports `methods/ir/locals/fused`; `CF_JVM_NO_FUSE=1` restores
      the M1 shape for A/B measurement.

### M3 (landed)

- [x] Whole-program analysis (`st_plan_arrays`) that classifies a global as a
      direct array when it is a 1-D scalar array, its address is never taken,
      and every access — in every core, including the init core — is an
      indexed access of the same width whose scale is exactly the element size
      and whose offset is a multiple of it.
- [x] Conservative provenance: addresses propagate through `COPY`, `ADD`/
      `ADD_IMM`/`SUB_IMM` (pointer ± constant) and flip-flop slots; any other
      use (argument, value, comparison, pointer into a different width) or a
      slot written with a non-address value disqualifies the array.
- [x] Accesses lower to `ST_ARR_BASE` + index + `ST_ARR_LD`/`ST_ARR_ST`
      (`iaload`, `daload`, `sastore`, … with the unsigned widening in place).
- [x] `<clinit>` allocates each used array (`newarray` + `putstatic`); the
      arrays are `private static final` fields.
- [x] Everything else keeps the byte-at-a-time heap accessors, so mixed
      programs (an escaped pointer next to a direct array) work unchanged.
- [x] `CF_JVM_BYTE_HEAP=1` restores the pre-M3 memory model for A/B;
      `CF_JVM_BYTEBUF_HEAP=1` selects the ByteBuffer heap accessors instead of
      byte assembly.
- [x] `tests/jvm/memory_mixed.c` covers direct, same-width-view, address-taken
      and cross-width globals in one program.
- [x] Three memory-bound workloads added to the benchmark (`scale_i32`,
      `sum_f64`, `copy_i64`).
- [x] `--jvm` rejects `--link`, `-c`, `--exe`, `--bare-metal` and `--verilog`
      with a clear diagnostic.

### M5 — the rest of C (landed)

Plan, in measured increments:

- [x] **M5.1 — libc shim: output and process.** `printf` with a constant
      format is lowered at compile time into a sequence of `PrintStream`
      calls: literal runs become `cf_print_bytes`, `%d`/`%i` become
      `print(long)`, `%u` becomes `Long.toUnsignedString`, `%x`/`%X`/float
      specs become a `PrintStream.printf` with the *Java* format derived from
      the C one, `%c`/`%s` get small helpers, and `%%` is a literal. `puts`,
      `putchar`, `exit` and `abort` are one-liners. Non-constant formats are
      rejected with a diagnostic (the shape C's own compilers treat as a
      safety hazard anyway). *Exit:* the `tests/programs` differential corpus
      runs under `java` and its stdout matches `clang -O2`.
- [x] **M5.2 — libc shim: memory, strings, math.** `memcpy`/`memmove`/`memset`
      (`System.arraycopy` / `Arrays.fill`), `strlen`/`strcmp` (small loops),
      `malloc`/`calloc`/`free` (an 8 MiB region in the shadow heap with an
      address-ordered free list, splitting and coalescing), `atoi`/`atol`/
      `atoll` (a digit loop), `sin`/`cos`
      (`Math.*`) and `getenv` (`NULL`, except `PATH` so non-nullness checks
      behave). Unlocks 12, 16, 29, 31, 37, 46, 47.
- [x] **M5.3 — stack frames.** `STACK_ADDR` lowers to `frame_base + imm`.
      A core with address-taken locals allocates `local_mem_bytes` from a
      static bump pointer (`SP`) at entry and restores it before every return,
      so `&local`, local arrays, structs on the stack and recursion work. The
      frame base is an extra JVM local (and a state slot in split parts). An
      8 MiB heap region is reserved for frames and another for malloc.
      Unlocks 06, 17, 20, 25, 34.
- [x] **Self tail calls.** `return f(args)` where `f` is the current core
      stores the arguments into the parameter slots and jumps back to the
      label after the prologue, so tail-recursive C loops instead of consuming
      the JVM stack. (Mutual tail calls are still ordinary calls.)
      Unlocks 05.
- [x] **M5.4 — indirect calls.** `CORE_ADDR` is the core id as a long, so a
      function pointer is an ordinary value (stored, passed, returned,
      compared, put in a table). `CALL_IND` stages the callee and arguments in
      scratch slots and `tableswitch`es over the core ids, invoking the
      matching core with its own arity. `qsort` itself is still missing: a
      generic callback dispatcher plus a sort in bytecode is a separate piece.
- [x] **M5.5 — atomics.** The frontend now accepts atomic builtins for this
      target; `ATOMIC_LD`/`ST`/`ADD`/`RMW`/`CAS` lower to the corresponding
      load/store/read-modify-write/compare-and-swap, with a two-cell spill for
      the address and the old value. The JVM target has **no threading model**
      (a program cannot create a Java thread), so plain operations are exactly
      atomic for every program it can compile; a hypothetical threaded host
      would need `VarHandle` accessors.
- [x] **M5.6 — variadic definitions.** The frontend accepts `va_start`,
      `va_arg`, `va_copy` and `va_end` for this target. A variadic core takes
      a hidden first parameter pointing at an 8-byte-slot area the caller
      packs with every argument; `va_start` returns a cursor into it, past the
      named parameters. Direct, tail and indirect calls all pack the area; a
      split variadic core forwards the hidden pointer through its state arrays.
      Unlocks 45; `tests/jvm/varargs.c` covers the ABI directly.
- [x] **M5.7 — the rest of the libc surface.** `strtol`/`strtoll`/`strtoul`/
      `strtoull` (whitespace, sign, `0x` and leading-`0` base prefixes, an end
      pointer), `strtod`/`atof` (scans the longest float prefix, then uses
      `Double.parseDouble` so the conversion is correctly rounded), `memchr`,
      `strcspn`/`strspn`/`strpbrk` and `strncat`/`strcat`. `snprintf` and
      `sprintf` with a literal format re-use the compile-time printf parser
      against a static `PrintStream` sink backed by a `ByteArrayOutputStream`,
      then copy `min(n-1, length)` bytes, terminate, restore the sink and
      return the full length. Unlocks 10 and 24;
      `tests/jvm/libc_extra.c` covers the surface.
- [x] **M5.8 — computed goto.** `&&label` becomes the label's dense id plus
      one (a non-null `long`), so addresses can be stored, compared and put in
      tables; `goto *p` pops the id and emits a `tableswitch` over every label
      whose address is taken in the function, with a trap (throw) for a value
      the switch does not name. The verifier gives `ST_JMP_IND` one CFG edge
      per address-taken label, so frames and reachability come from the same
      dataflow as static branches. In a split core each case stores the live
      locals and returns the target part's index, so the label set crosses
      parts as data. Unlocks 36; `tests/jvm/computed_goto.c` covers
      forward/backward dispatch, a local table and address identity, and a
      generated >64 KiB dispatcher runs through the automatic split.
- [x] **M5.9 — alloca.** `__builtin_alloca` is accepted for this target. The
      size is evaluated once, the frame arena is bumped by
      `((size + 15) & ~15) + 16`, and the returned address is rounded up to 16
      (so it suits any scalar). A core that calls `alloca` gets the same
      per-activation frame as an address-taken local, even when it has none:
      the prologue marks the arena and every return rolls `SP` back, so the
      allocations live until the function returns and no bookkeeping is
      needed inside loops. Unlocks 44; `tests/jvm/alloca.c` covers dynamic
      arrays, a formatted tag, a loop, alignment and recursion.
- [x] **M5.10 — `qsort` and `vsnprintf`.** `qsort` is an insertion sort in
      bytecode over `size`-strided elements; the comparator is a core id, so a
      second helper `cf_cmpdisp` dispatches it by `tableswitch`-style chain
      with its own two-argument call site. The scratch element comes from the
      frame arena and is released before returning. `vsnprintf` (and the
      `vsprintf`/`vprintf` shapes) parse a *runtime* format: each conversion's
      C spec is copied into a Java spec (length modifiers stripped, `i`→`d`),
      the value is taken from the `va_list` cursor and rendered through
      `java.util.Formatter`; `%f` without flags/width/precision-only uses the
      exact `BigDecimal` path, `%s` builds the string from the heap, `%u`
      uses `Long.toUnsignedString`, and the result is copied into the caller's
      buffer with truncation. Unlocks 13 and 43; `tests/jvm/qsort.c` and
      `tests/jvm/vsnprintf.c` cover both.
- [x] **M5.11 — SIMD-shaped C.** The target stays scalar: every frontend
      vectorisation entry point now excludes the JVM (the min/max and
      shifted-max templates were missing the gate, so they emitted `V*` ops
      the backend does not lower). Vectorised C therefore compiles as its
      scalar loop and produces identical results. Unlocks 39. Lowering `V*`
      natively is still future work and would not change the corpus result.
- [x] **M5.12 — split methods that carry a frame.** The public dispatcher of a
      framed split core allocates the heap frame once (`cf_stack_alloc`) and
      stores its base in the state array at the reserved frame slot; the
      verifier already marks that slot as a `long` in the entry frame, so every
      part's prologue loads it like any other local and `STACK_ADDR` works
      unchanged. The dispatcher releases the frame when the part loop finishes.
      This also exposed and fixed a splitter bug: a mid-block split recorded
      every part start except the last one, so a single-block method could
      claim "1 part" and still exceed 64 KiB. The generated >64 KiB test now
      has a framed variant. Unlocks 38 — the differential corpus is complete.
- [ ] **Beyond the corpus:** see [Pending work](#pending-work). The
      JVM-specific item left is native `V*` lowering; it is an improvement,
      not a conformance gap.

### M5 delta (libc, frames, tail calls)

The `tests/programs` differential corpus is the measurement: 49 C programs
whose stdout and exit code are diffed against `clang -O2`.

| | programs matching clang |
| :--- | ---: |
| before M5 (`EXTERN_CALL` rejected) | 0/49 |
| after M5.1 (printf/puts/exit) | 29/49 |
| after M5.2 (memory/strings/malloc/math) | 36/49 |
| after M5.3 + self tail calls | 39/49 |
| after function pointers and atomics | 40/49 |
| after variadic definitions | 41/49 |
| after the remaining libc surface | 43/49 |
| after computed goto | 44/49 |
| after `alloca` | 45/49 |
| after `qsort` and `vsnprintf` | 47/49 |
| after scalar SIMD and framed split methods | 49/49 |
| after the formatter, runtime formats, strto*, heapsort and malloc reuse | **50/50** |

**The first M5 increments found seven real backend bugs**, all now fixed and
covered by the suite:

- `MUX_TST1`'s arms were swapped: `(n & 1) ? a : b` computed the opposite
  branch. This made `collatz`'s inner step `3n+1`/`n>>1` inverted and hung the
  program at run time. (The benchmark corpus had been comparing only values
  that coincidentally matched, which is exactly why the differential suite
  matters.)
- `MUX_CMP_IMM` had the same inversion (`x > 5 ? a : b` took `b` when the
  comparison was true).
- `BR_CMP_IMM` sign-extended the 16-bit immediate for *unsigned* comparisons:
  `v >= 0xA000u` compared against `0xFFFFA000`, so the Game-Boy-style memory
  map classified everything as one region.
- An aggregate static initializer at `base + k` was not recognised as a
  direct-array access: element 0 went into the Java array and the rest into
  the shadow heap, so a `static const uint16_t[]` was half-initialised.
- `OP_ARG.aux` is a *register* index, not the argument position (an integer
  and a float argument can both be register 0), so mixed int/FP calls — every
  `printf("%f", …)` — mapped the wrong argument. Arguments are now positional.
- A call to a core returning `float`/`double` pushed the ABI result as `F64`
  instead of the raw `I64` bits, so the `longBitsToDouble` that follows saw
  the wrong type. Only visible once a float-returning function survived
  inlining.
- `(unsigned long long) -> double/float` used `(x>>>1)*2 + (x&1)`, which
  rounds halfway cases the wrong way. It now parses the exact decimal
  (`Long.toUnsignedString` + `Double/Float.parseFloat`), which is
  correctly rounded.

Two more issues were in the shim itself and are noted because they show where
Java and C differ: `PrintStream.printf` uses the *default locale* (a comma
decimal separator on this machine) — fixed with `Locale.ROOT`; and
`Formatter` rounds half-up while C rounds half-even on the exact binary value —
`%f` now goes through `BigDecimal.setScale(prec, HALF_EVEN).toPlainString()`.

Later increments found more, each pinned by a test: an argument temp retired
at the `ARG` node instead of the call that reads it (function pointers), the
atomic store operand order, `alloca`'s result missing a temp (it overwrote
another value's slot), SROA promoting one element of an escaping struct array
(the taint is now scoped to the local object since the C frontend records each
object's frame extent, so one escaping struct no longer disables promotion for
the whole function), and the splitter never recording the last mid-block
segment start.

**What the shim is not.** It is not a general runtime library: only the
functions listed above exist, and each format conversion must be one the shim
knows. `printf`/`snprintf` still require a literal format (compile-time
parsing makes them exact); `vsnprintf` accepts a runtime format and parses it
in the helper, delegating each conversion to `java.util.Formatter`. Two Java/C
differences survive there: `%g` keeps trailing zeros (Java's formatter), and an
integer precision such as `%.3d` is stripped (Java rejects precision on
integers). These are documented behaviours, never crashes.

**Formatted output into a buffer.** `snprintf`/`sprintf` with a literal format
reuse the same parser: the shim points its static `SINK` (`System.out`
normally) at a fresh `PrintStream` over a `ByteArrayOutputStream`, emits the
same literal/`PrintStream` calls as `printf`, then copies
`min(n-1, length)` bytes into the caller's heap buffer, writes the NUL,
restores `SINK = System.out` and returns the full length (so truncation still
reports how much the result would need). The caller's buffer and size are
evaluated once and spilled to two cells while the format arguments run. A
`snprintf` whose *own* arguments call `snprintf` is safe: a call is
materialised at its own node before the enclosing call is lowered, so the
inner call finishes and restores the sink before the outer one installs its
own. (The lowering also refuses a `snprintf` reached while another is
formatting, as a guard against a future fusion change.)

### Variadic ABI

A C variadic definition needs a callee-side contract: `va_start` must produce a
cursor into storage holding the unnamed arguments. The JVM has no register
save area or argument stack to point into, so the target defines one:

- **Callee signature.** A variadic core is emitted as
  `static long f_<name>(long area, long a0, …, long aN-1)`: a hidden first
  `long` is a pointer into the shadow heap where the caller stored every
  argument, then the named parameters as usual. IR local *s* is JVM local
  `2s + 2` in that method; the verifier's slot model is unchanged, and its
  stack-map frames are prefixed with the one hidden `long`.
- **Caller packing.** At a call site the arguments (already through the C
  default promotions, so each is one 64-bit value) are evaluated once and then
  `ST_VA_AREA` allocates `8 × nargs` bytes from the same bump arena the
  address-taken-local frames use, stores each value in an 8-byte slot, and
  records the base in a reserved local. The named arguments are reloaded from
  the area rather than re-evaluated, so an argument with side effects still
  runs once. `ST_VA_LEAVE`, after the call, releases the area and leaves the
  result on the operand stack.
- **Cursors.** `va_start(ap, last)` is `OP_VA_BASE(VA_VARARGS, 8 × N)` where
  *N* is the named-parameter count: the area holds the named arguments in
  slots `[0, N)` and the unnamed ones after them. `va_list` is a plain
  `char *`; `va_arg` loads the requested width from the cursor and advances
  by 8 (all promoted scalars occupy one slot), `va_copy` copies the cursor,
  and `va_end` is a no-op. A struct argument also occupies one slot, holding
  the address of the caller's object (struct values are addresses on this
  target), so `va_arg(ap, struct S)` reads that pointer and copies the object
  into a frame temp: the `va_arg` result can be written without modifying the
  caller's argument, as C requires. 128-bit `long double` remains a
  diagnostic.
- **Indirect and tail calls.** An indirect call whose signature is variadic
  packs an area when any candidate core is variadic; each such case pushes the
  area pointer before its own named arguments, so one shared area serves cores
  with different named-parameter counts. A self tail call with exactly the
  named parameters still becomes a loop (the hidden pointer is a parameter and
  stays put); a self tail call that also passes varargs takes the ordinary
  call path, because a loop would accumulate one area per iteration.
- **Split methods.** A variadic core that exceeds the monolithic budget keeps
  its hidden pointer in the extra state-array slot `sl[max_locals + 1]`: the
  dispatcher copies JVM local 0 there, and each part reloads it directly from
  `sl` (no extra JVM local, so no extra frame entry). The parts themselves are
  ordinary `([J[D)I` methods.
- **Arena discipline.** The area lives until the call returns, then the caller
  restores `SP`; nested calls (including variadic calls in argument position)
  each own a disjoint area. An exception thrown through a call skips the
  release, which is harmless because the JVM terminates the program with that
  exception. Because the pointer is a per-call argument and not a global, the
  ABI is re-entrant and has no thread-shared state.

Program 45 (`long double` varargs) now matches `clang -O2`; long double is f64
on this target and the program only uses values that are exact in both. Program
43 additionally calls `vsnprintf`, which is still the missing libc piece.

### M4 (landed)

- [x] **CFG local dataflow in the verifier.** Blocks start at labels and at the
      core entry; a worklist fixpoint computes the local vector at every block
      entry, joins disagreements to `top`, and checks each load against the
      *join* state. The linear pass is kept for the operand stack, call arity
      and max-stack; a block that no path reaches is a diagnostic, because an
      unreachable block would need a frame no path can justify.
- [x] **Frames from the verifier.** Every branch target gets its joined local
      vector; every depth-0 instruction and every control transfer publishes
      the local state after it (a legal split point, and the state an internal
      branch join starts from). Vectors are deduplicated by content, so a
      method normally needs one or two distinct frames.
- [x] **Classfile v52 + `StackMapTable`.** `full_frame` entries (unambiguous,
      and cheap here because the frames are few). The two hand-written helpers
      with internal branches (`cf_lnot`, `cf_d2ul`) get a frame each.
- [x] **Method splitting for >64 KiB methods.** Monolithic emission is tried
      first and its instruction offsets are recorded. If the body is too large,
      the IR is cut into **single-entry regions**: consecutive basic blocks are
      merged while the region fits the budget, and a label starts a part unless
      every edge into it starts inside the region (a backward edge into it from
      further on counts as outside, because it may leave the region). A block
      that is still larger than the budget is cut at stack-depth-0 points
      inside it. Each part is `static int f_<core>_p<k>(long[] sl, double[]
      sd)`: the prologue loads the entry state, every control transfer stores
      the exit state and returns the next part index, `-1` means done (the
      value is left in `sl[max_locals]`). The public `f_<core>` allocates the
      arrays and `tableswitch`es until a part reports done.
      An earlier "group several blocks per part" attempt was reverted: it
      branched inside a part with the `-1/0/1` comparison shape while the
      comparison had already been materialised as a 0/1 flag, so every
      `CC_EQ`/`CC_LT`/`CC_LE`/`CC_GE` branch inside a merged region went the
      wrong way. `c_branch_flag` is the 0/1 test now, and
      `tests/jvm/region_cond.c` pins every condition code to it. Merging also
      exposed a second latent bug: a part that ended in a `jmp` to the very
      next instruction emitted nothing at all (the jump is a no-op inside a
      part), so the method fell off its end and failed verification. It now
      hands control to the next part explicitly.
- [x] **Force-split switch** `CF_JVM_FORCE_SPLIT=<bytes>` so the splitter runs
      on every existing workload; `CF_JVM_FLAT_BOOL=1` selects the branchless
      comparison materialisation.
- [x] **Tests**: every corpus program is also re-emitted with a 64-byte part
      budget and must produce the native result; the whole differential corpus
      runs the same way (`python3 tests/jvm_diff.py --split=64`, part of
      `make test-jvm-diff`); a generated function whose monolithic body is
      >64 KiB is compiled with no env var at all (which forces the automatic
      path) and compared with the native JIT. A test file whose feature the
      host targets do not implement starts with `ORACLE: clang` and is checked
      against clang instead of the native backend (`tests/jvm/va_aggregate.c`
      is the first one).
- [ ] **`VarHandle` re-test.** Deferred, with the reasoning below: the expected
      win is confined to heap-bound programs and the interpreter penalty that
      made `ByteBuffer` opt-in applies to any library-call accessor. Typed
      arrays remain the default; `CF_JVM_BYTEBUF_HEAP=1` is still the measured
      alternative.

## Supported netlist subset (M1)

Accepted: `CONST`, `COPY`, integer ALU (`ADD/SUB/MUL/SDIV/SMOD/UDIV/UMOD/AND/OR/XOR/SHL/ASR/LSR/NEG/BITNOT/LNOT/ABS`,
`CMP`), the `*_IMM` forms, `MUX`/`MUX_CMP_IMM`/`MUX_TST1`, sign/zero extensions,
`DSP_ADD_SHL`/`DSP_ADD_ASR`/`DSP_MADD`/`DSP_MSUB`, `SMULH`/`MULHI32`, FP
`FADD/FSUB/FMUL/FDIV/FNEG/FABS/FSQRT/FFLOOR/FMIN/FMAX/FCMP`, `DSP_FMADD`/`DSP_FMSUB`,
`ITOF/UTOF/FTOI/FTOU/F32<->F64`, `FFLOP_RD/WR`, `GLOB_ADDR`, `STR_ADDR`,
`MEM_LD/MEM_ST` (all widths), `LABEL/JMP/BRZ/BRNZ/BR_CMP/BR_CMP_IMM/BR_FCMP`,
`ARG`, `CORE_CALL`, `CORE_TAIL`, `RET`.

Rejected with a diagnostic naming the op, wire and core: `STACK_ADDR`,
`CORE_ADDR`, `CALL_IND`, `JMP_IND`, `LABEL_ADDR`, `SWITCH_TBL`, atomics,
`V*` SIMD, bare-metal intrinsics, inline asm, `EXTERN_CALL`.

`EXTERN_CALL` rejection matters: a program that touches libc needs the shim
(M5). The M1 corpus is written to be free of extern calls.

## Measuring against a real JVM

Protocol (run by `bench/jvm/run.py`):

1. **Same source, four engines**
   - CFabric native JIT (`./cfabric -DCF_NATIVE_MAIN prog.c`) — the baseline
     with the same frontend and optimizer.
   - `clang -O2` on the same C source.
   - CFabric `--jvm` → `CFProgram.class` on OpenJDK.
   - `javac` baseline of the same algorithm in Java (same loop shape,
     `long`/`double`).
2. **Warmup and measurement** — 2 s warmup, 2 s measured window (500 ms with
   `--quick`); per-call time is `elapsed / calls`. Native timing runs the
   workload in-process (`bench/jvm/native_timer.h`) so process startup is not
   charged to it.
3. **JVM modes** — default tiered; `--modes all` adds `-XX:TieredStopAtLevel=1`
   (C1), `-XX:-TieredCompilation` (C2) and `-Xint` (interpreter).
4. **Correctness gate** — every row compares the returned value across all
   four engines; a mismatch fails the run before timing is reported.
5. **Environment** — Homebrew OpenJDK 27 at `/opt/homebrew/opt/openjdk/bin`
   (not on `PATH`); `run.py` looks at `JAVA_HOME`, then the Homebrew and Linux
   paths, then `java`. Apple Silicon, otherwise idle.

### Measured results (M1)

OpenJDK 27.0.1.1, 2 s warmup / 2 s measured, 2026-12-13:

| Workload | CFabric JIT | clang -O2 | JVM tiered | javac | JVM/javac |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `fib(32)` | 12.1 ms | 7.0 ms | 6.06 ms | 6.02 ms | **1.01×** |
| `sieve(2e6)` | 4.9 ms | 4.1 ms | 5.26 ms | 6.59 ms | **0.80×** |
| `mandelbrot(512², 200)` | 57.5 ms | 39.5 ms | 47.0 ms | 47.5 ms | **0.99×** |
| `collatz(2e6)` | 383 ms | 96.7 ms | 318.6 ms | 318.0 ms | **1.00×** |
| `scale_i32(1M × 9)` | 6.2 ms | 0.81 ms | 6.21 ms | 0.91 ms | 6.81× |
| `sum_f64(1M × 4)` | 6.0 ms | 5.7 ms | 5.21 ms | 4.42 ms | 1.18× |
| `copy_i64(256K × 16)` | 1.7 ms | 0.88 ms | 2.24 ms | 0.85 ms | 2.64× |

All seven results are bit-identical across the four engines (including the
binary64 Mandelbrot and `sum_f64` checksums), which is the real gate.

The last three rows are the memory-bound kernels. `scale_i32` and `copy_i64`
are 2.6–6.8× behind `javac` because C2's SuperWord vectorizes `int[]`/`long[]`
loops and our IR is a scalar, 64-bit-valued netlist (the JVM target has the
frontend vectorizer disabled). They are *not* behind because of the memory
model any more: the JVM column now matches the CFabric native JIT column
(6.21 vs 6.2 ms, 2.24 vs 1.7 ms), and both are scalar. Vectorizing those loops
is a shared netlist/IR optimization, not a JVM-backend one.

The same corpus across JIT modes (`--modes all`, 500 ms windows — indicative):

| Workload | tiered | C1-only | interpreter |
| :--- | ---: | ---: | ---: |
| `fib` | 1.01× | 2.2× | 2.2× |
| `sieve` | 0.80× | 0.95× | 3.5× |
| `mandelbrot` | 0.99× | 1.02× | 1.6× |
| `collatz` | 1.00× | 1.16× | 2.7× |

(C1 timings for `fib` vary by up to 3× between runs on an otherwise idle
machine; treat that cell as indicative.)

Ratios are CFabric-class time ÷ javac time; lower is better.

### M2 delta (expression fusion + temp reuse)

Same-run A/B: the same sources emitted with `CF_JVM_NO_FUSE=1` (M1 shape) and
with fusion, then timed back to back by `bench/jvm/Harness.java`. Best of three
1.2 s windows per cell; `-Xint` needs the long window because every bytecode
counts.

| Workload | M1 interp (ns/op) | M2 interp (ns/op) | Δ | M1 C1 (ns/op) | M2 C1 (ns/op) | Δ |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `fib(32)` | 741.3 M | 655.1 M | **−11.6 %** | 22.66 M | 22.63 M | −0.1 % |
| `sieve(2e6)` | 569.3 M | 490.2 M | **−13.9 %** | 16.63 M | 16.49 M | −0.8 % |
| `mandelbrot(512²)` | 1479.4 M | 1226.8 M | **−17.1 %** | 88.71 M | 89.08 M | +0.4 % |
| `collatz(2e6)` | 28046.7 M | 20531.8 M | **−26.8 %** | 788.2 M | 792.7 M | +0.6 % |

Generated code size (`--stats`, methods + IR instructions + JVM locals):

| Workload | M1 ir / locals | M2 ir / locals | fused |
| :--- | ---: | ---: | ---: |
| `fib` | 97 / 22 | 71 / 18 | 13 |
| `sieve` | 420 / 52 | 306 / 46 | 57 |
| `mandelbrot` | 522 / 76 | 358 / 62 | 82 |
| `collatz` | 177 / 28 | 143 / 22 | 17 |

Compile time is unchanged (frontend-dominated, ~0.2–0.4 ms per program).

The interpreter gap to `javac` moves from 3.1/4.1/2.0/3.7× to 2.2/3.6/1.6/2.7×
(that is where the remaining M3 win is: memory access on `sieve`, per-call
overhead on `fib`). **C1 barely moves**, which is the interesting result: C1
already builds its own register/stack form, so removing our store/load pairs
does not change its compiled code much. C2 does not move either, as
predicted. Milestone 2 therefore bought interpreter-class execution, not
JIT-class execution — exactly what the mode split in M1 implied.

### M3 delta (typed Java arrays)

Same-run A/B on the five memory-bearing workloads, best of three 1.5 s windows
per cell. "M2 heap" is `CF_JVM_BYTE_HEAP=1` (shadow heap, byte-at-a-time);
"M3" is the default. Both were verified to return identical results.

| Workload | mode | M2 heap (ns) | M3 arrays (ns) | delta |
| :--- | :--- | ---: | ---: | ---: |
| `scale_i32` | interp | 1465 M | 427 M | **−70.8 %** |
| `scale_i32` | C1 | 57.2 M | 14.18 M | **−75.2 %** |
| `scale_i32` | tiered | 13.65 M | 7.66 M | **−43.9 %** |
| `sum_f64` | interp | 879 M | 112 M | **−87.2 %** |
| `sum_f64` | C1 | 28.9 M | 5.83 M | **−79.9 %** |
| `sum_f64` | tiered | 8.58 M | 5.86 M | **−31.7 %** |
| `copy_i64` | interp | 1083 M | 109 M | **−89.9 %** |
| `copy_i64` | C1 | 38.0 M | 3.98 M | **−89.5 %** |
| `copy_i64` | tiered | 9.90 M | 2.81 M | **−71.7 %** |
| `sieve` | interp | 378.9 M | 381.9 M | +0.8 % |
| `sieve` | tiered | 6.07 M | 6.09 M | +0.5 % |
| `mandelbrot` | interp | 965.8 M | 918.4 M | −4.9 % |
| `mandelbrot` | tiered | 51.2 M | 53.5 M | +4.5 % |

What the table says:

- **Wide accesses were the whole problem.** `sum_f64` (8-byte loads) goes from
  879 M to 112 M ns in the interpreter and `copy_i64` from 1083 M to 109 M; a
  64-bit load used to be eight `baload`s plus shifts and is now one `laload`.
- **The win survives every tier**, which is the point of choosing typed arrays
  over a library accessor: C1 drops 75–90 % and the interpreter 71–90 %.
- **`sieve` and `mandelbrot` do not move.** `mandelbrot` is compute-bound, and
  `sieve` falls back to the shadow heap: its inner loop is strength-reduced
  (`addr += i` over `addr = base + j`), i.e. the address carries *two* dynamic
  terms that the analysis cannot turn back into one element index. A byte
  access was already a single `baload`, so nothing is lost — but the case is
  recorded below as a coverage limit.
- **A ByteBuffer view is not a substitute.** Measured before typed arrays
  existed, swapping the byte accessors for `java.nio.ByteBuffer` absolute
  get/put made `scale_i32` 58 % faster under C2 but **4.5× slower in the
  interpreter** (each access is a virtual call into the buffer class). It stays
  opt-in (`CF_JVM_BYTEBUF_HEAP=1`) for heap-bound programs run under C2; typed
  arrays are the default because they are fast in every tier.
- **Compile time** grows ~5 % (`st_plan_arrays` scans every core twice); the
  JVM backend is still well under a millisecond on this corpus.
- **Bounds checks caught a miscompile during development.** A wrong element
  index surfaced as `ArrayIndexOutOfBoundsException` instead of silent
  corruption, which is the failure mode to prefer while the analysis is young.

### M4 delta (`StackMapTable` + splitting)

Three questions, three paired measurements (same machine, same run, min of
three windows; the absolute level drifts between sessions, the ratios do not).

**(1) Does the verifier upgrade cost anything?** No. The bytecode emitted for
every workload is identical to M3 apart from constant-pool indices; the class
also gains a `StackMapTable` and the version moves 49 → 52. Timing the M3
(v49, no table) and M4 (v52, frames) classes in the same session:

| Workload | C1 | C2 | interpreter |
| :--- | ---: | ---: | ---: |
| `fib` | 1.00× | 0.97× | 0.88× |
| `sieve` | 1.05× | 0.97× | 0.99× |
| `mandelbrot` | 1.01× | 1.00× | 0.98× |
| `collatz` | 1.02× | 0.97× | 0.98× |
| `scale_i32` | 1.05× | 0.95× | 0.99× |
| `sum_f64` | 1.00× | 1.01× | 1.04× |
| `copy_i64` | 0.99× | 0.99× | 1.00× |

(M4/M3, lower is better for M4.) Everything is inside the noise band; the
frames are metadata, not code.

**(2) Branchy or branchless comparison materialisation?** `c_bool` turns the
`-1/0/1` result of `lcmp`/`fcmp` into 0/1. The javac shape is two tiny blocks
with a branch; the alternative is sign arithmetic (`(r | -r) >> 31`, …). Same
run, both shapes from the same binary (`CF_JVM_FLAT_BOOL=1` selects flat):

| Workload | mode | branchy (ns) | flat (ns) | flat/branchy |
| :--- | :--- | ---: | ---: | ---: |
| `sieve` | C2 | 6.13 M | 7.30 M | **1.19×** |
| `sieve` | C1 | 12.53 M | 13.31 M | 1.06× |
| `sieve` | interp | 358.6 M | 367.9 M | 1.03× |
| `collatz` | C1 | 507.9 M | 529.8 M | 1.04× |
| `collatz` | interp | 14879 M | 15658 M | 1.05× |
| `fib` | C1 | 16.58 M | 14.63 M | **0.88×** |
| others | all | — | — | 0.99–1.01× |

So the branch shape wins exactly where the frontend lowers `!x`/`a < b` in a
condition (`sieve`'s inner test is `CMP` → `BRZ`), and loses where the boolean
is data (`fib` under C1). The javac shape is the default; the flat form stays
behind the switch and is also used automatically when the comparison result is
not the only value on the operand stack (the deeper values are not part of the
locals-only frame model). This also corrected an M4 regression that was first
blamed on the frames: the flat form was accidentally forced, and the sieve gap
disappeared once the comparison fed the branch again.

**(3) What does splitting cost?** Forced part budgets, same run, monolithic vs
split, C2 (`python3 bench/jvm/run.py --quick --split=<bytes>`, two runs; the
benchmark already reports the median of three calls per workload):

| Workload | 256 B/part | 1000 B/part |
| :--- | ---: | ---: |
| `sieve` | **3.05×** | 1.00× |
| `collatz` | **1.73×** | 1.00× |
| `scale_i32` | 1.10× | 0.94× |
| `copy_i64` | 1.09× | 1.08× |
| `mandelbrot` | 1.02× | 1.00× |
| `fib` | 1.05× | 1.00× |
| `sum_f64` | 0.88× | 0.88× |

At 1000 bytes per part only `copy_i64` and `sum_f64` still split (38 and 58
parts under the old label-aligned rule, 2 and 4 now), and both land within
10 % of their monolithic form. At 256 bytes `sieve`'s 641-byte body is cut
inside its hot loop, and a loop that genuinely straddles a part boundary pays
the state-array round trip per iteration — inherent to the state-passing model
and what the 56 KiB automatic budget exists to avoid. `collatz` (275 bytes,
three parts) keeps its whole loop in one part and still costs 1.73×, but its
interpreter cost is only 1.18×, so the residue is JIT code layout around the
part method rather than a crossing. Every other workload merges its whole loop
into one part and is indistinguishable from monolithic.

Measured against the label-aligned splitter this replaced, at 256 B/part:
`sieve` 5.64× → 3.05×, `collatz` 3.63× → 1.73×, `mandelbrot` 1.95× → 1.02×,
`copy_i64` 3.56× → 1.09×, `sum_f64` 1.60× → 0.88×.

**Exit criteria.** The generated >64 KiB function (`tests/test_jvm_target.py`)
compiles with no env var, runs, and returns the native value; every corpus
program also passes with a 64-byte part budget, which exercises the trampoline
on every construct in the corpus.

### What the numbers say

- **Under C2 the code shape barely matters.** Both the one-local-per-wire
  lowering and the fused form land within a few percent of `javac` on all four
  workloads, and the sieve beats it. C2 rebuilds SSA from locals regardless of
  how verbose the bytecode is, which is exactly what the design assumed.
- **Under the interpreter it matters a lot, and fusion is worth 12–27 %.**
  After M2 the interpreter is still 1.6–3.6× behind javac's bytecode. The two
  remaining costs are visible in the table: memory access (`sieve`, where each
  byte goes through a helper) and per-call overhead (`fib`, where the callee
  is recursive and cannot be inlined).
- **C1 is insensitive to code shape** (−0.8 % … +0.6 %): it compiles our
  verbose and fused bytecode to about the same code, so matching `javac`
  under C1 needs the ABI/algorithmic items (per-call work), not fewer
  instructions.
- **The JVM column is not a criticism of the native JIT's design; it is a
  measurement of this corpus.** Recursive `fib` and `collatz` show the gap
  between C2's inlining/cmov work and CFabric's current codegen; `mandelbrot`
  and `sieve` are close to clang. Those two native gaps are separate
  optimization work, tracked outside this target.
- **The memory model is no longer the memory-bound bottleneck.** After M3 a
  provably-safe global array is a Java primitive array, and memory-bound
  kernels match the native JIT. What is left on `scale_i32`/`copy_i64` is C2's
  SuperWord vectorizing `int[]`/`long[]` loops that our scalar netlist cannot
  express — a shared IR/graph optimization, not a backend one.

### Reproducing

```sh
make
make test-jvm                       # correctness, skips without a JDK
make test-jvm-diff                  # the corpus vs clang, then through the splitter
make bench-jvm                      # the table above
python3 bench/jvm/run.py --quick --modes all
python3 bench/jvm/run.py --quick --split 256   # cost of the state trampoline
python3 tests/jvm_diff.py --split=64           # the corpus at 64 bytes/part
```

## Pending work

The differential corpus is complete (50/50), so everything below is an
improvement beyond it rather than a conformance gap. Sizes are rough: S is a
localised change, M needs a design decision, L is a project of its own.

| Area | Task | Why it matters | Size |
| :--- | :--- | :--- | :--- |
| Codegen | Lower the `V*` ops natively | It is the only code-generation gap left, and the array benchmarks are the ones that lose: `scale_i32` is 6.8× and `copy_i64` 2.6× behind `javac` under C2, which SuperWord-vectorizes `int[]`/`long[]` loops. Emitting 128-bit values (two `long`s or an arena-backed temp) for `VLOAD`/`VADD`/`VMAX`/`VMIN`/`VSPLAT`/`VSTORE` would let the JVM run the frontend's vector templates instead of their scalar fallback. | L |
| Threads | `VarHandle` atomics | Only relevant if a host ever calls the class from several threads; today the target has no threading model, so plain operations are exactly atomic. | L |
| Types | 128-bit `long double` | `long double` is f64, so a program that needs binary128 precision silently gets double. A true 128-bit value needs a pair or an arena temp through arithmetic, `printf`, `strtod` and `va_arg`. | L |

Each is gated on a prerequisite, not on effort alone:

- **`V*`.** The spike has to show that the *netlist* carries `V*` ops for a
  benchmark kernel, and today it does not: the native backend *does* lower
  `V*` and `scale_i32` is still 6.2 ms there against clang's 0.81 ms, so the
  template matcher produces no vector code for these loops at all.
  Re-enabling the frontend vectorizer for this target is the real
  prerequisite, and that is a shared IR project; even then, lane emulation on
  the JVM has to beat the scalar loop C2 already optimizes. Native `V*`
  lowering is **not** the next cheap win it looks like.
- **`VarHandle`.** A `VarHandle` accessor would also cost the interpreter
  (the reason `CF_JVM_BYTEBUF_HEAP` stays opt-in) and needs classfile 53 or an
  `Atomic*Array` stand-in for the shadow heap. Without a host that calls the
  class concurrently it is dead weight.
- **binary128.** Needs a precision contract: exact binary128 means
  `BigInteger`-based soft float, double-double is faster and gives ~106 bits.
  No corpus program needs more than 53 bits of mantissa.

Deliberately out of scope unless a host demands it: a threaded runtime (the
generated class cannot start threads), IEEE-754 binary128, and libc surface
beyond what C programs commonly compile against.

None of the three is a conformance gap — the corpus is 50/50 — and if nothing
in the table is wanted, the target is done.

## Known limitations (after M5)

- Temp reuse is block-local: a value live across blocks keeps its slot for the
  whole method. Functions with tens of thousands of live cross-block values
  can still approach the 65535-slot limit, and are rejected with a diagnostic
  rather than silently miscompiled.
- Method splitting bundles consecutive blocks into single-entry regions, so a
  small loop normally sits entirely inside one part. Two shapes still cost: a
  loop whose body alone exceeds the budget is cut inside the loop and pays a
  state-array round trip per iteration (measured above), and a label entered
  from another region or by a computed goto has to start a part. Because a
  part is entered only at its first instruction, the region rule is what keeps
  that sound: a label joins a region only when every edge into it starts
  inside the region.
- Split parts allocate two arrays per call to the split core (one `long[]`,
  one `double[]`, sized by the local high-water mark) and copy every live local
  at each boundary. That is the price of keeping one state model instead of a
  register-allocation pass over the whole core.
- The bytecode `max_stack` is twice the IR stack-entry high-water mark plus
  the fusion slack (20 slots), because a `long` occupies two JVM slots and the
  IR model counts values. Fusion evaluates a chain at its user's position, so
  the emitted stack can also rise above what the linear IR model sees; an
  expression that packs a dozen `long`s into one return showed the earlier
  `+6` slack was too small (caught by the JVM verifier as "Exceeded max stack
  size", never as silent corruption).
- A `double` converted straight to `long` and then returned carries a frontend
  `SXTW` in the netlist (the value is treated as a 32-bit int). The JVM target
  implements the netlist faithfully, so values above 2^31 truncate where the
  native JIT happens to keep the full 64-bit result. This is a frontend/netlist
  issue, visible only through `--jvm` comparison with the native JIT; it is not
  reachable from the current corpus.
- `c_bool`'s branch shape only describes a locals-only frame when the
  comparison result is alone on the operand stack; inside a larger expression
  the flat, branchless form is used instead because the deeper stack values
  are not part of the frame model.
- `VarHandle`/`MemorySegment` accessors were not pursued: typed arrays already
  cover every provably-safe global, and the M3 `ByteBuffer` measurement
  (4.5× slower in the interpreter) applies to any library-call accessor.
  `CF_JVM_BYTEBUF_HEAP=1` remains the opt-in alternative for heap-bound code.
- Direct arrays are limited to 1-D scalar globals whose address never escapes
  and whose accesses are all the same width. Everything else (multi-dimensional
  arrays, `&global`, views through a different element width, structs) uses the
  shadow heap, where a 16/32/64-bit access is still assembled byte by byte.
- The shadow heap and the direct arrays coexist, so a program that uses both
  keeps the array bytes in the heap as well (the heap is `data_used` bytes;
  direct arrays are allocated separately). Memory use can therefore be up to
  2× the C layout for such programs.
- Addresses that carry two dynamic terms (strength-reduced `base + j` then
  `addr += i`, or an access with both a folded index and an `idx` operand)
  fall back to the shadow heap rather than being decomposed. Recovering them
  needs the element index tracked as an expression, not a single wire.
- The libc shim covers `printf`/`snprintf`/`sprintf`/`vsnprintf`/`vsprintf`
  (the first three need a literal format), `puts`, `putchar`, `exit`/`abort`,
  `memcpy`/`memmove`/`memset`, `strlen`/`strcmp`,
  `strtol`/`strtoll`/`strtoul`/`strtoull`/`strtod`/`atof`, `memchr`,
  `strcspn`/`strspn`/`strpbrk`, `strncat`/`strcat`, `qsort`,
  `malloc`/`calloc`/`free` (8-byte boundary tags, first fit over an
  address-ordered free list, splitting and neighbour coalescing),
  `atoi`/`atol`/`atoll`, `sin`/`cos` and `getenv` (NULL except `PATH`).
  `strtol`/`strtoul` saturate at the type limits, both `strtod` and `strtof`
  understand `inf`/`infinity`/`nan(...)` and hexadecimal floats, `%g`,
  integer precision and `-0.0` match C, `printf`/`snprintf` accept a runtime
  format, and `qsort` is a heapsort. The allocator never returns memory to
  the host and its region is fixed at 8 MiB, so the peak live set still has
  to fit; `free` returns blocks to the list for reuse.
- A framed core (address-taken locals or `alloca`) can be split: the frame
  base travels in the splitter's state arrays and the dispatcher owns its
  allocation and release. A computed-goto core splits too: the address-taken
  labels always start parts and the tableswitch returns a part index.
- `alloca` memory comes from the frame arena and is freed by the return that
  ends the activation, exactly like C. A loop that allocates keeps growing the
  arena until the function returns (also like C); the region is 16 MiB.
- Only *self* tail calls become loops; mutual tail recursion still consumes the
  JVM stack.
- Label addresses are the core's dense ids plus one, so they can be stored
  and compared but mean nothing outside the function; a static initializer
  cannot hold one (the frontend diagnoses it; use a local array). A
  computed-goto core used to be kept monolithic; it now splits like any
  other, with the label set carried as part indices.
- `printf`/`snprintf` `%f` on a negative zero prints `0.0000` without the sign:
  the exact formatter goes through `BigDecimal`, which has no signed zero. The
  value keeps its sign in arithmetic; only the printed sign is lost (the
  corpus never prints `-0.0`).
- Atomic builtins are plain operations: the target cannot start threads, so
  there is no concurrently observable reordering. They are not a substitute
  for `VarHandle` if the class is ever called from foreign threads.
- Variadic definitions are complete except for `va_arg` of a 128-bit `long
  double` (which is f64 here anyway). `va_arg` of a struct copies the
  caller's object into the callee's frame, so the result is a fresh object as
  C specifies. `vsnprintf`/`vsprintf` accept a runtime format. A variadic
  call allocates one area from the same bump arena as stack frames; the
  caller releases it on return, so only calls in progress hold memory.
- Vectorised C is compiled as its scalar loop; the `V*` netlist ops are not
  lowered by this backend (the target's design is scalar stack code). The
  frontend vectorizer is disabled for this target, and lowering `V*` here
  would not close the array gap on its own: the native backend does lower it
  and `scale_i32` is still 6.2 ms against clang's 0.81 ms, so the missing
  vector code is a netlist/IR issue (see Pending work).
- Recursion depth is bounded by the JVM thread stack (`-Xss`), not by the C
  stack; non-tail deep recursion surfaces as `StackOverflowError`.
- Division by zero throws `ArithmeticException` where C has undefined
  behaviour; `long` shifts mask the count to 63 bits.
