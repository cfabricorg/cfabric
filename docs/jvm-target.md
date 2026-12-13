# JVM target (`--jvm`) — typed stack IR + classfile emitter

Status: **milestone 3 complete** — scalar integer/FP subset, classfile v49,
typed-array + shadow-heap memory model, expression fusion and block-local
temp reuse, measured against OpenJDK 27, `javac` and `clang`.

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

The verifier is load-bearing: it is the same dataflow that a `StackMapTable`
(v50+) will need, and it turns lowering bugs into a compiler diagnostic instead
of a `VerifyError` at runtime. It already paid for itself twice during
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
`FCMP`, `LABEL`, `JMP`, `BRZ`, `BRCMP`, `CALL`, `RET`, `RET_VOID`, `MEM_LD`,
`MEM_ST`, `INVOKE`.
Types: `I32`, `I64`, `F32`, `F64`, `REF`, `VOID`.

Invariants the verifier enforces:

- the operand stack is **empty** at every label, branch and return;
- every local is definitely assigned before a load and keeps one type (with
  one documented exception: the prologue retypes a parameter's raw 64-bit ABI
  slot into an FP local);
- every branch target resolves inside the same program;
- call arity matches the callee's declared parameters.

## JVM backend decisions

| Topic | Decision | Why |
| :--- | :--- | :--- |
| Classfile version | **49.0 (Java 5)** | The inference verifier accepts it; no `StackMapTable` needed. v50+ upgrade comes after the IR verifier is proven. |
| C ABI | every core → `static long f_<name>(long …)` | One register-class-free ABI. FP values travel as raw bits (`doubleToRawLongBits` / `longBitsToDouble` at the boundary). |
| Parameter slots | flip-flop slot *i* is JVM local `2i` | The frontend already places parameters in the first flip-flop slots, so no copy is needed at the ABI boundary. |
| Memory | one `static byte[] H` shadow heap | Addresses are `long` offsets. Globals live at `[0, data_used)`, string literals after it; `__cf_init_globals` runs from `main`, so global initializers need no data blob. |
| Loads/stores | generated helper methods (`cf_ld32`, `cf_st64`, …) | Keeps call-site bytecode small (inlining budget) and does the little-endian assembly in one place. |
| Division | `cf_udiv` / `cf_urem` / `cf_ucmp` helpers | JVM has only signed `long` division; `Long.divideUnsigned` is an intrinsic. |
| Control flow | direct `goto`/`if` for the netlist CFG | JVM allows irreducible control flow; `switch (pc)` is only needed for computed goto (`OP_JMP_IND`), which milestone 1 rejects. |
| Code shape | fuse single-use same-block expressions | Removes the `store`/`load` pair per expression; see the M2 delta below. |
| Memory | typed Java arrays where provable, shadow heap otherwise | `?aload`/`?astore` is one opcode in the interpreter and vectorizable under C2; see the M3 delta below. |
| Method size | reject > 64 KiB code with a diagnostic | Splitting along basic blocks is milestone 4. |
| SIMD | frontend vectorizer disabled for this target | Scalar lowering only; `V*` ops are a later phase. |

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
4. **M4 — verifier upgrade + method splitting.**
   `StackMapTable` emission from the IR verifier (v52), and split >64 KiB
   methods along basic blocks.
5. **M5 — the rest of C.**
   `STACK_ADDR`/frames (per-thread heap stack), varargs, indirect calls,
   atomics, SIMD (`V*` ops → scalar loops first), libc shim, tail-call
   rewriting.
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

### M4 … M6

See the milestone list; each one lands with its own measured delta.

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
make bench-jvm                      # the table above
python3 bench/jvm/run.py --quick --modes all
```

## Known limitations (after M3)

- Temp reuse is block-local: a value live across blocks keeps its slot for the
  whole method. Functions with tens of thousands of live cross-block values
  can still approach the 65535-slot limit, and are rejected with a diagnostic
  rather than silently miscompiled.
- No `StackMapTable` (classfile v49): the inference verifier accepts the class,
  but modern-verifier coverage and `StackMapTable` are M4.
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
- No libc: `printf`, `malloc`, `memcpy` are unavailable, so the corpus uses
  only arithmetic and static arrays.
- No function pointers, computed goto, varargs, atomics or SIMD.
- Recursion depth is bounded by the JVM thread stack (`-Xss`), not by the C
  stack; deep recursion surfaces as `StackOverflowError`.
- Division by zero throws `ArithmeticException` where C has undefined
  behaviour; `long` shifts mask the count to 63 bits.
