# JVM target (`--jvm`) — typed stack IR + classfile emitter

Status: **milestone 1 complete** — scalar integer/FP subset, classfile v49,
shadow-heap memory model, measured against OpenJDK 27 and `javac`.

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
3. **M3 — memory fast path.**
   Replace the byte-at-a-time shadow heap with `MemorySegment` (Java 22+) or a
   `VarHandle` byte-array view, and pattern-match provably-safe array accesses
   to real Java arrays so C2 drops bounds checks and vectorizes.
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

### M2 … M6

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
| `fib(32)` | 16.3 ms | 10.8 ms | 9.25 ms | 9.52 ms | **0.97×** |
| `sieve(2e6)` | 7.7 ms | 6.5 ms | 8.37 ms | 10.36 ms | **0.81×** |
| `mandelbrot(512², 200)` | 91.7 ms | 62.4 ms | 74.3 ms | 74.4 ms | **1.00×** |
| `collatz(2e6)` | 609.5 ms | 151.7 ms | 500.1 ms | 499.4 ms | **1.00×** |

All four results are bit-identical across the four engines (including the
binary64 Mandelbrot checksum), which is the real gate.

The same corpus across JIT modes (`--modes all`, 500 ms windows — indicative):

| Workload | tiered | C2-only | C1-only | interpreter |
| :--- | ---: | ---: | ---: | ---: |
| `fib` | 0.98× | 1.09× | 2.12× | 4.65× |
| `sieve` | 0.81× | 0.82× | 0.93× | 4.33× |
| `mandelbrot` | 1.00× | 1.03× | 1.03× | 1.95× |
| `collatz` | 1.03× | 1.01× | 1.16× | 3.72× |

Ratios are CFabric-class time ÷ javac time; lower is better.

### What the numbers say

- **Under C2 the code shape barely matters.** A one-local-per-wire lowering
  with a `load/load/op/store` body per netlist node lands within a few percent
  of `javac` on all four workloads, and beats it on the sieve. C2 rebuilds SSA
  from locals regardless of how verbose the bytecode is, which is exactly what
  the design assumed.
- **Under C1 and the interpreter it matters a lot.** The interpreter is
  2–4.7× slower than javac's bytecode: that is the cost of the extra
  instructions we emit, and it is the number M2 (code shaping) targets. Fib is
  the worst case (no inlining of recursion, most overhead per call).
- **The JVM column is not a criticism of the native JIT's design; it is a
  measurement of this corpus.** Recursive `fib` and `collatz` show the gap
  between C2's inlining/cmov work and CFabric's current codegen; `mandelbrot`
  and `sieve` are close to clang. Those two native gaps are separate
  optimization work, tracked outside this target.
- **Memory-heavy C is the next lever.** `sieve` writes one byte per prime and
  still wins here because the loop is integer-bound, but every access is a
  helper call over `byte[]`. M3 (`MemorySegment`/`VarHandle` and real Java
  arrays for safe accesses) is where memory-bound kernels should improve.

### Reproducing

```sh
make
make test-jvm                       # correctness, skips without a JDK
make bench-jvm                      # the table above
python3 bench/jvm/run.py --quick --modes all
```

## Known limitations of M1

- One local per netlist wire → functions above ~16k wires exceed the JVM's
  65535-slot local limit and are rejected with a diagnostic (M2 fixes this
  with liveness-based temp reuse).
- No `StackMapTable` (classfile v49): the inference verifier accepts the class,
  but modern-verifier coverage and `StackMapTable` are M4.
- Shadow heap: every load/store is a helper call over `byte[]`; a full
  `long`/`int` accessor is assembled byte by byte (M3).
- No libc: `printf`, `malloc`, `memcpy` are unavailable, so the M1 corpus uses
  only arithmetic and static arrays.
- No function pointers, computed goto, varargs, atomics or SIMD.
- Recursion depth is bounded by the JVM thread stack (`-Xss`), not by the C
  stack; deep recursion surfaces as `StackOverflowError`.
- Division by zero throws `ArithmeticException` where C has undefined
  behaviour; `long` shifts mask the count to 63 bits.
