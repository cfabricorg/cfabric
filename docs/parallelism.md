# Automatic Thread Parallelization

Use `./cfabric --explain-parallel examples/c/raytracer.c` to see which C
loops the compiler outlines and why others stay serial. This flag enables
thread parallelism and writes the decisions to stderr. Combine it with
`--parallel=N` to cap the workers. The report lists up to 1,024 loop
decisions per translation unit and counts any omitted entries. An outlined
loop can still run inline when the runtime has too little work or only one
available thread. See the [paired measurements](compiler-audit.md#r01b-results).

> This document is about parallelising the **program CFabric compiles**
> (`--parallel`). For making the **compiler itself** faster — parallel `--link`,
> harness parallelism, and per-pass timings — see
> [`compile-parallelism.md`](compile-parallelism.md).

CFabric compiles C99 to a flat netlist and runs it on one core. This document
specifies how it exploits the other cores: **data-parallel `for` loops are
automatically split across OS threads**, with no pragmas, no `-fopenmp`, no
thread library in the source, and no new IR.

Status: **threads and RTL unroll shipped** (C99 and TypeScript), RV64 harts scaffolded but blocked.
`--parallel` parallelizes `raytracer.c` unmodified for a 4.61× speedup with
byte-identical output (§2.4, §7), and in TypeScript ([`src/frontend/ts/parallel.inc`](../src/frontend/ts/parallel.inc))
parallelizes pure numeric nested `for` reduction loops and pure binary self-recursion
(`fib` 5.21×, `mandelbrot` 5.08× combined with 2-wide NEON, §9.5); the RTL target
gets N datapath lanes from the same flag. The two backends' structural limits and
the debugging notes for the RV64 livelock are in §8 and §9.

---

## 1. Why the architecture makes this unusually cheap

| # | Property | Consequence |
| :-- | :--- | :--- |
| 1 | The netlist is already SPMD — every value lives in a callee-saved flip-flop or a framed spill, and there is no global mutable compiler state at run time | Threads need **no recompilation, no re-allocation, no register renaming**. Only a separate stack. |
| 2 | The synthesizer already re-parses a loop body from a token range — the 2× unroller does it twice (`c_synth.c:3760`) and the SIMD vectorizer does it too (`c_synth.c:3818`) | Outlining a parallel body reuses an existing, exercised primitive |
| 3 | Phase 2 already builds a fresh `s_locals[]` and synthesizes a body into a new core from a token index (`c_synth.c:5024-5095`) | "Compile a region into its own function" is a solved problem here |
| 4 | Externs are resolved at **compile** time into `movz/movk` immediates (`bitstream_arm64.c:981`) | No lazy `dlsym` at call time ⇒ no initialization race between workers |
| 5 | A parallel region is expressible with existing opcodes: `OP_CORE_ADDR` + `OP_ARG` + `OP_EXTERN_CALL` | **Zero backend changes** for ARM64 and x86-64 |

The FPGA metaphor extends rather than breaks: `OP_V*` SIMD is parallelism
*within* a core, threads are replication *of* the fabric, `--verilog` will emit N
datapath instances, and the RV64 bare-metal target has secondary harts that
`bm_rv64.c` currently parks.

---

## 2. Measured feasibility

All numbers from this machine: Apple Silicon, 8 logical CPUs (4 performance +
4 efficiency cores), macOS.

### 2.1 Can worker threads execute the JIT slab?

This is the load-bearing risk, because `cf_fabric_exec_enable()` uses
`pthread_jit_write_protect_np` on macOS ARM64, and that flag is **per thread**.

```
8 threads, same JIT'd function:                          identical results, no SIGBUS
8 threads, disjoint-row writes + read-only globals + sqrt extern:
                                                          byte-identical to serial
```

Workers never touch the write-protect flag; the mapping is execute-enabled by
default for threads that have not cleared it. Verified on ARM64; Linux (x86-64)
is covered by the portability gate and uses a process-wide `mprotect` with no
such subtlety.

### 2.2 Thread cost

| threads | spawn cost |
| :--- | :--- |
| 1 | 0.02 ms |
| 4 | 0.03 ms |
| 8 | 0.06 ms |

**≈7 µs per thread.** A fork-join per parallel loop is affordable at the scales
CFabric targets (a 2.7 ms raytracer pays ~2 % overhead). No thread pool is
required for v1.

The C frontend estimates work before dispatch. A nested loop keeps the
runtime minimum of 32 trips for two workers. For flat loops, count body
tokens and add 128 per apparent call. Weights up to 48, up to 128 and above
128 use respective thresholds of 262,144, 65,536 and 8,192 trips. Smaller
known loops stay serial. Dynamic bounds scale the runtime work estimate,
leaving actual iteration bounds unchanged. For dynamic non-unit steps the
estimate rounds the step down to a power of two. These heuristics reflect
measurements on one host and can misprice a short inner loop or costly call.

### 2.3 Scaling

Latency-bound ALU kernel, 100 M dependent iterations per unit:

| threads | wall for N units | aggregate speedup |
| :--- | :--- | :--- |
| 1 | 70.20 ms | 1.00× |
| 2 | 74.41 ms | 1.89× |
| 4 (P-cores) | 70.36 ms | **3.99×** |
| 8 (P+E) | 103.41 ms | **5.43×** |

The efficiency cores are ~1.4× slower in aggregate, so static equal blocks would
leave threads on P-cores idle. Chunking must be finer than the thread count.

### 2.4 Measured result: parity with OpenMP

The same `raytracer.c`, one back-to-back batch, in-process ms per render (min of
6). CFabric `--stats exec`, clang/gcc print their own in-process timer:

| Engine | ms/render | vs serial |
| :--- | ---: | ---: |
| clang `-O3` serial | 4.061 | 1.00× |
| gcc-16 `-O3` serial | 3.702 | 1.00× |
| gcc-16 `-O3 -fopenmp` t=2 | 1.990 | 1.86× |
| gcc-16 `-O3 -fopenmp` t=4 | 1.053 | 3.52× |
| gcc-16 `-O3 -fopenmp` t=8 | 0.768 | 4.82× |
| **CFabric serial** | **3.765** | 1.00× |
| CFabric `--parallel=2` | 1.960 | 1.92× |
| CFabric `--parallel=4` | **1.031** | 3.65× |
| CFabric `--parallel=8` | **0.816** | **4.61×** |

CFabric tracks OpenMP within 6 % at every thread count (faster at 2 and 4,
6 % behind at 8) while requiring **no pragma, no `-fopenmp`, no thread library,
no source change**, and with `checksum=25701928` byte-identical to the serial
run. `--parallel=1` is indistinguishable from serial (3.767 vs 3.765 ms), so
outlining the loop body costs nothing.

On a pure-ALU kernel (`pt.c`: 400 × 200 000 dependent adds) the same machinery
scales 79.0 ms → 19.8 ms (3.99× on 4 threads) → 11.6 ms (6.8× on 8), matching the
raw thread-scaling ceiling from §2.3.

**Conclusion: the realistic target was parity, and parity is what it delivers.**
The differentiator is not raw speed — it is that the transformation is automatic,
free at compile time, and usable in embeddings where OpenMP cannot be linked.
Any benchmark that shows a "CFabric parallel" column must show the OpenMP column
next to it.

---

## 3. What "automatic" must prove

The C frontend filters candidates while parsing a counted loop, then checks
the outlined body in the netlist before optimization. The counter must be
local to the loop. When a candidate fails or requires a runtime alias check,
lowering runs again to remove rejected sites and insert the checks in the
caller. The compiler verifies each guarded window again on replay. If a
proof fails on replay, a final pass keeps all sites serial to preserve source
order. These extra passes can increase compile time.

**R1 — Disjoint writes.** Private stack slots belong to each worker. For each
captured array, [affine analysis](../src/ir/affine.h) uses constants,
the outer counter and bounded inner counters to enclose all accessed bytes.
The [dependence check](../src/ir/dependence.h) combines reads and writes.
With any write, a common byte stride times the loop step must have magnitude
at least as large as the entire interval, including the last byte accessed.

For `img[(y*320+x)*3+k]`, where `0 <= x < 320` and `0 <= k < 3`, row
`y` touches bytes `960*y` through `960*y+959`. The next row starts at
`960*y+960`. A recurrence such as `a[i] = a[i-1]+1` spans two elements
with a stride of one, so it fails. Derived row pointers and unknown bounds
that prevent a proof stay serial.

**Multiple arrays.** Two inputs can overlap if both are read-only. For each
pair involving a write, the compiler first looks for evidence of a separate
allocation. A direct, unpublished `malloc` or `calloc` result is independent
of a different live capture. Two names for the same IR value stay serial
when either is written.

If separation remains unknown on a 64-bit host, the caller compares inclusive
byte ranges before dispatch. The ranges cover offsets from the base through
the final possible iteration, including negative strides and access widths.
They can cover unused gaps. Address wrap, an empty range or possible overlap
selects one chunk. That worker uses the original iteration step, and unused
reduction slots start at zero. Running 32 cyclic chunks on a single thread
would reorder a recurrence. Disjoint ranges retain the usual worker budget.

`--explain-parallel` reports `static separation` or `runtime alias check`.
This describes the generated code. The actual choice depends on the addresses
supplied at each call. The [dispatcher test](../tests/core/test_parallel.py)
records chunk counts for [these calls](../tests/core/parallel_alias.c).

**R2 — Calls and private arguments.** Summaries follow direct calls,
including recursion, and reject unknown or ordered effects. The compiler
requires private stack addresses for pointer arguments at each call edge.
The raytracer can pass local outputs to `shade` and `trace_hit`. A helper
that also reads shared data requires evidence that a captured array is a
fresh, unpublished allocation. The sudoku helper that writes through a
pointer to global `CAND` fails the private argument check. These facts live
in temporary tables and leave the 16-byte node layout unchanged.

**R3 — Reductions.** `sum += expr`, `sum ^= expr` or `sum |= expr` on a local
declared **outside** the loop becomes a per-chunk partial folded after the join
in **chunk-index order**. Integer addition, xor and or are exactly associative,
so the result is bit-identical to the serial loop; *floating-point* accumulators
are therefore **rejected** — reordering FP addition changes the rounding, and
that is not an optimization. `*=`, `&=`, `-=` are rejected too (no neutral
element, or non-commutative).

**R4 — Captures.** Any outer local the body reads (`img`, `W`, `H`) is captured
by value into a context struct on the **caller's stack**, whose address is
passed to the worker entry points. No globals, no arena, and re-entrant.

Anything else ⇒ the loop is left exactly as it is today, **silently**. Rejected:
`break`/`continue`/`goto`/`return` in the body, calls to the impure libc set
(`printf`, `malloc`, `rand`, `fopen`, …), writes to globals, calls that hand a
global object to a callee (it may write through that pointer), calls to a core
that is not provably pure, array/struct/f32 captures, and nested regions (a loop
inside an already-outlined body). Being skipped is the correct outcome for an
optimization: `--parallel` must never turn a working program into a compile
error, and it must never change its results.

---

## 4. Design

Three layers; the third requires no changes at all.

### 4.1 Frontend — `try_synth_parallel_for()` (`src/c_synth.c`)

Hooked immediately after the SIMD attempt at `c_synth.c:3818`, where
`in_s / in_e / body_pos / iv_name / iv_loc / bound / step` are all in hand.

1. **Eligibility** — R1–R4 plus a trip-count and cost floor.
2. **Capture scan** — walk `[body_pos, body_end)`, collect identifiers that
   resolve through `find_local()` to outer locals and are not declared inside
   the body (a `prescan`-style pass, cf. `prescan_escaped_locals` at
   `c_synth.c:4534`). Classify each as read-only or reduction.
3. **Reserve the core** — create `IPCore __cf_par_<n>` with
   `(int64 chunk, int64 nchunks, void *ctx)` and record a synthesis site.
4. **Emit the call site** — build the ctx struct on the caller's stack
   (`OP_STACK_ADDR` + `OP_MEM_ST` per capture), then
   `cf_run_parallel(OP_CORE_ADDR(body), nchunks, ctx)`, then fold the
   `nchunks` partials into the reduction target.
5. **Deferred body synthesis** — after all function cores exist, synthesize the
   recorded sites at the end of the node stream (main's range must stay
   contiguous). Per site:

```
__cf_par_n(chunk, nchunks, ctx):
    i  = ctx->init + chunk * step        ; iv flip-flop
    if (!(i < ctx->bound)) goto end
top:
    <body tokens, re-synthesized>
    i += nchunks * step
    if (i < ctx->bound) goto top
end:
    ctx->partial[chunk] = acc            ; reduction, else omitted
    ret
```

`nchunks` is a compile-time constant (`CF_PAR_CHUNKS`, 32), so `partial[]` is a
fixed-size stack array and the fold is 32 loads plus 32 combines.

### 4.2 Runtime — `cf_run_parallel()` (`src/runtime.c`)

```c
typedef void (*cf_par_fn)(int64_t chunk, int64_t nchunks, void *ctx);
void cf_run_parallel(cf_par_fn fn, int nchunks, void *ctx, int64_t trips);
```

`trips` is the caller's trip-count estimate; it exists only so a 3-iteration loop
runs the chunks inline (`nt = trips / 16`) instead of paying for a spawn.

- static `pthread_t[64]`, no allocation, no pool;
- workers pull chunks from a static `_Atomic int` counter, so a slow E-core
  thread cannot stall the P-cores on a static split;
- the calling thread participates as a worker (saves one spawn);
- if already inside a parallel region on this thread (thread-local guard), it
  runs serially — nested parallel regions degrade instead of deadlocking;
- exported and **pre-bound** in `cf_resolve_extern()`'s fast table (the same
  mechanism that binds `printf` and `malloc`), so the JIT'd call needs no
  `dlsym` and no `-rdynamic`.

### 4.3 Backends

| Target | Behaviour |
| :--- | :--- |
| ARM64 | nothing to change — the outlined core is an ordinary core |
| x86-64 | nothing to change |
| wasm32 | gated off (no threads in the MVP; needs the threads proposal + shared memory) |
| `--verilog` | **spatial unroll**: N independent datapath lanes evaluated in one FSM state, i.e. HLS `UNROLL`. There are no threads in hardware, and the generated module has a single external memory port, so only straight-line, memory-free, call-free bodies qualify. Area grows ~N×, and the reduction chain (if any) lengthens by N — exactly the trade an HLS user makes with `UNROLL`. |
| bare-metal RV64 | gated off; **v4** wakes the parked harts, per-hart stacks, AMO counter, CLINT IPI |

---

## 5. Deliberate limits of v1

- Loops are eligible in **any** core, not just `main`: the context block lives
  in the caller's frame, so a region is re-entrant, and a region entered from
  inside another one degrades to serial via the runtime's thread-local depth
  guard. Recursive callees are classified co-inductively (assume pure on a back
  edge), so a self-recursive pure function like the raytracer's `shade()` is not
  mistaken for impure.
- One loop nest level: a loop inside an already-outlined body is not itself
  outlined (it would be a nested region that the runtime serializes anyway).
- No `--verilog`, no `--bare-metal`, no wasm.
- **Off by default.** `--parallel` enables it, `--parallel=N` caps the thread
  count. Automatic-on-by-default would silently change `printf` interleaving,
  `rand()` sequences and anything timing-sensitive.

---

## 6. Verification strategy

A parallel loop is a pure optimization, so the test is differential:

- every parallelized example must produce **byte-identical stdout** to
  `--no-parallel`, on ARM64 and on x86-64 (Rosetta), and on the Linux x86-64
  portability gate;
- run twice and compare — no run-to-run variation (the reduction fold order is
  fixed by chunk index);
- the existing `make test` suite must stay green;
- the bench adds three columns, not one: `CFabric`, `CFabric --parallel`,
  `clang -O3 -fopenmp`.

---

## 7. Status: phases 1–2 are implemented

| Phase | Scope | Est. | Outcome |
| :--- | :--- | :--- | :--- |
| 0 | Feasibility probes (§2) | done | go / no-go — **go** |
| 1 | Splitter, stack ctx, `cf_run_parallel`, R1/R2/R4 | done (~700 LOC) | `--parallel` works end to end |
| 2 | Reductions (R3) | done (~200 LOC) | `raytracer.c` parallelizes **unmodified**: 4.61× |
| 3 | `--verilog --parallel=N` | done (~150 LOC) | N datapath lanes, Verilator-clean |
| 4 | RV64 multi-hart bare metal | **scaffolding landed, blocked** | boot stub + dispatcher work; region path livelocks |

### 7.1 What is implemented

- `src/c_synth.c` — `try_synth_parallel_for()` (eligibility, capture scan,
  reduction classification, call-site emission), `synth_parallel_sites()`
  (deferred outlined-core synthesis), hooked into the generic `for` lowering so
  that all existing unroll/SIMD specializations keep priority.
- `src/runtime.c` — `cf_run_parallel()`, `cf_hw_threads()`,
  `cf_set_par_threads()`; pre-bound in `cf_resolve_extern()`.
- `src/opt.c` — `cf_opt_validate_parallel()`: proves every `__cf_par_*` core
  free of shared stores, impure externs, impure callees, shared-address
  arguments (`OP_ARG` fed by `OP_GLOB_ADDR`/`OP_STR_ADDR`) and port I/O before
  any optimization runs, and aborts with a diagnostic otherwise.
- `src/main.c` — `--parallel`, `--parallel=N`, `--par-unroll=N` (forces the
  spatial-unroll path on a native target so the transformation is testable by
  differential comparison).
- `src/c_synth.c` — `try_synth_unroll_for()`: N lanes plus a serial tail loop,
  guarded by `par_body_unrollable()` (no memory subscript, no call, no control
  flow).
- `src/opt.c` — `cf_opt_validate_unrolled()`: the netlist-level backstop over
  just the unrolled node range (no memory/call/I/O op inside it).

### 7.2 Verified behaviour

| Check | Result |
| :--- | :--- |
| 5 examples, serial vs `--parallel`, byte-identical stdout | 5/5 identical |
| Same program run 5× under `--parallel` | 1 distinct output (deterministic) |
| Global store in a parallel loop | skipped (no region), output still correct |
| `printf` in a parallel loop | skipped (no region), output still correct |
| Callee that writes a global | skipped (no region), output still correct |
| Callee that writes a global *through a pointer argument* (`assign_in(CAND,…)`) | skipped — 200/200 runs identical (was a race: ~1/150 runs differed) |
| `double` accumulator in the loop | skipped — folding would change rounding |
| Loop inside an ordinary (non-`main`) function | region created, output identical |
| Loop calling a self-recursive pure function | region created, output identical |
| Bench kernels: Mandelbrot / Raytracer | 4.65× / 4.66× on 8 threads, identical |
| `--par-unroll=2,3,4,8` on a 37-trip loop | identical to serial (tail handled) |
| `--verilog --parallel=1,2,4,8` | datapath grows 16→39→55→87 wires, Verilator-clean |
| Bench kernels: the other 7 | not eligible (loop-carried deps), untouched |
| Linux x86-64 portability gate (clang and gcc builds) | `tests/core/test_parallel.py` 24/24, byte-identical |
| `make test` | 278 PASS, 0 FAIL |

### 7.3 Known limits (see §5)

- Loops are eligible in **any** core. The context block lives in the caller's
  frame, so a region is re-entrant; a region entered from inside another one
  degrades to serial via the runtime's thread-local depth guard. Recursive
  callees are classified co-inductively (assume pure on a back edge), so a
  self-recursive pure function like the raytracer's `shade()` is not mistaken
  for impure.
- One nest level: a loop inside an already-outlined body is not itself outlined.
- Reductions are integer-only and limited to `+=`, `^=`, `|=`. `*=`, `&=`, `-=`
  and every floating-point accumulator are rejected rather than mis-folded — an
  earlier revision folded every reduction with `OP_ADD` and silently corrupted
  `xor_s` in `sort_quick.c`, which is why the op is now recorded per site.
- Index disjointness is guaranteed only by "the store address depends on the
  parallel iv" plus the validity check; `a[iv % 2]` would slip through. The
  constant-coefficient Banerjee test in R1 is the next soundness step.
- The shared-argument rule is syntactic: a call that receives a *local pointer*
  which happens to point into a global (e.g. `long *p = CAND; f(p);`) is not
  detected. Callees receive at most the global's address directly in the
  patterns that matter today; full points-to analysis is future work.
- Spatial unroll (RTL) needs a straight-line body with no memory access and no
  call. The module exposes one external memory port, so two lanes could not
  issue a load in the same cycle; and the backend has no cross-module call
  mechanism. This is a datapath-synthesis feature, not a general parallelizer.
- Coverage is honest: 2 of 9 benchmark kernels are eligible. Collatz, the sieve,
  `fib`, both sudokus and both sorts are loop-carried or recursion-bound, and
  parallelizing them needs algorithmic changes, not a compiler flag.
- Guarded off for `--verilog`, `--bare-metal`, wasm32 and RV64.

### 7.4 RV64 multi-hart: scaffolding landed, end-to-end blocked

The bare-metal RV64 image now boots an SMP-capable stub (`src/bm_rv64.c`):

- secondary harts get their own 1 MB stack (`sp = 0x81000000 - hart*0x100000`),
  enable `mstatus.FS` themselves, and park on a `BOOT_READY` flag until the boot
  hart has zeroed the data arena and published the handshake block;
- a 512-byte dispatcher at a fixed address implements
  `cf_run_parallel(fn, nchunks, ctx, trips)`: publish the job, release the
  harts, drain a chunk counter with `amoadd.w`, and wait for
  `CHUNKS_DONE == nchunks` — so it is correct whether one hart or all eight
  participate;
- one byte per hart in the handshake block records participation, which is how
  a test can prove helpers joined even though QEMU's RISC-V TCG is
  single-threaded and no speedup is observable;
- `OP_EXTERN_CALL cf_run_parallel` lowers to a PC-relative `auipc/addi/jalr`
  into the dispatcher instead of the usual "externs are unavailable" abort.

Verified: the full RV64 differential suite (24 kernels x 2 profiles) still
passes, the image boots with `-smp 1..8`, and the dispatcher assembles and
runs without trapping.

**Blocked:** with the gate enabled, a parallel region livelocks — no trap, no
output past the first statement, and `-d int` logs nothing, so it is a spin, not
a fault. The outlined core's netlist looks correct (induction check against the
constant bound, 4x-unrolled body, `i += nchunks*step`, back edge, partial store,
`ret`), and the call site resolves to the dispatcher. The remaining suspects are
the interaction between the hand-written dispatcher's callee-saved registers
(`s0`/`s1`/`s2`) and the outlined core's prologue, or the inner-loop remainder
path. `--parallel` is therefore still gated off for `--bare-metal`; the stub and
dispatcher stay because they are regression-tested, and flipping the gate back
is a one-line change once the livelock is found.

---

## 8. Open problems

The two remaining axes are limited by the *backends*, not by the analysis. Both
were built as single-FSM, single-memory-port targets, and neither can express
concurrent work without a protocol change.

**RTL (`--verilog`).** Each module exposes one external memory port
(`mem_addr`/`mem_wdata`/`mem_we`/`mem_rdata`) and the FSM assumes `mem_rdata` is
valid the cycle after the address is presented — there is no stall or ready
handshake. Consequently:

- N lanes cannot issue loads in the same cycle, which is why spatial unroll is
  restricted to memory-free bodies;
- N *module instances* would need an arbiter, and an arbiter is only correct if a
  losing master can stall — which this FSM cannot;
- the backend also has no cross-module call mechanism, so a body that calls
  another function cannot be emitted at all.

A general solution needs: a `mem_ready` input plus a stall state in the emitted
FSM, a generated top-level that instantiates N replicas with a round-robin
arbiter, and a call protocol between modules. That is a redesign of the module
interface (and of the Verilator testbench), not a flag.

**RV64 bare metal.** See §7.4: the stub and dispatcher are done and
regression-tested, but a parallel region livelocks with no trap logged.

**Coverage.** 2 of 9 benchmark kernels are eligible. The other seven (Collatz,
the sieve, `fib`, both sudokus, both sorts) are loop-carried or recursion-bound:
parallelising them is an algorithmic change, not a compiler one. More analysis
will not move that number.

---

## 9. Hard-won details

Notes for whoever picks this up. Every item below cost real time once.

### 9.1 The RV64 bare-metal image is position-sensitive

- Addresses in the `0x8000_xxxx` window **cannot** be built with `lui` alone:
  `lui rd, 0x80000` sign-extends to `0xffffffff80000000`, so the access faults
  on a `tval` of `0xffffffff80000200`. Build them as
  `lui rd, 0x800` / `slli rd, rd, 8` / `addi rd, rd, low`
  (`rv_emit_win_addr` in `src/bm_rv64.c`).
- `add_fixup()` records the **current** emission offset, so it must be called
  *before* the instruction pair it patches — not after.
- A new PC-relative target needs its own `RFIX_*` kind. Do not smuggle it
  through `RFIX_CORE_PCREL` with a fake core index: that indexes `g_cf.cores[]`
  out of bounds and ASan reports a `BUS on unknown address`.
- `put32` does not bound-check. When a size grows with `data_used`, an overflow
  silently corrupts the compiler's own stack long before the post-hoc
  `if (p > sizeof(stub))` runs. Use the checked writer.

### 9.2 RISC-V encoding traps

- `amoadd.w` is funct5 `00000`; funct5 `00001` is `amoswap.w`. They differ in
  one bit and both run.
- `llvm-objdump` needs `--mattr=+m,+a,+f,+d` to decode atomics; without it they
  print as `<unknown>` and look like an encoding bug.
- A `jal`/`bge`/`beqz` displacement is relative to *its own* instruction
  address, and a "patch it later" site must remember the offset of the
  instruction, not of the cursor after it — an off-by-4 there sends a woken hart
  into a self-jump, which looks exactly like a hang.

### 9.3 Debugging a JIT'd program that hangs

- `qemu-system-riscv64 ... -d int -D log` distinguishes a spin (empty log) from
  a fault loop (`fault_fetch`/`fault_store` with `epc`/`tval`). Both present as
  "no output".
- `-netlist` prints to **stderr**, and if the program is then *executed* natively
  a bare-metal kernel dies on its first UART access — its stdout buffer is lost.
  Use `--bare-metal` (which does not execute) when inspecting a bare-metal
  netlist.
- QEMU's RISC-V TCG is single-threaded: `-smp N` runs N harts, but never in
  parallel. Timing cannot demonstrate a speedup; use an in-memory participation
  record instead (§7.4).
- Build with `cc -fsanitize=address -Isrc -Iinclude src/*.c` — it found the
  out-of-bounds core-index read in seconds that `-d int` could not.

### 9.4 Parallelization gotchas that already bit

- Fold reductions with **their own operator**. Folding every partial with
  `OP_ADD` silently corrupted the `xor_s` reduction in `sort_quick.c` (`ok=0`
  with an identical hash).
- Reject floating-point accumulators: regrouping FP addition changes the
  rounding, so a "transparent" optimization would change printed output.
- Outlined bodies need their own escaped-locals pre-scan. Relying on the stale
  `s_escaped_names` from the previous function happened to work for one example
  and crashed another with `cannot take address of non-lvalue`.
- Recursive callees must be classified co-inductively (assume pure on a back
  edge), or a self-recursive pure function like the raytracer's `shade()` is
  mistaken for impure and silently disables the region.
- The loop head must invalidate the wire cache; the cache describes one basic
  block. Reusing it across a back edge produced code that never terminated.

### 9.5 TypeScript frontend (`--parallel[=N]`)

The TypeScript frontend ([`src/frontend/ts/parallel.inc`](../src/frontend/ts/parallel.inc))
reuses the same `cf_run_parallel()` work-stealing runtime (in both JIT and
standalone `--exe` builds) and the same `cf_opt_validate_parallel()` safety
validator. Because TypeScript heap pools and refcounts are single-threaded,
parallel outlining is restricted to provably pure, call-free, allocation-free
numeric regions:

1. **Nested numeric `for` reduction loops** (`try_emit_ts_parallel_loop`):
   outlined into `__cf_par_N(chunk, nchunks, ctx)` with 32 cyclic chunks and
   deterministic chunk-order folding. Inner loops inside workers still receive
   `TS_TYPE_INT` versioning and 128-bit NEON/SSE2 vectorization (`mandelbrot.ts`:
   24.72 → 4.87 ms, **5.08×** on Apple Silicon ARM64).
2. **Pure `TY_F64` binary self-recursion** (`try_emit_ts_parallel_binrec`):
   above threshold, expands 6 levels into 64 LPT-sorted tasks (largest
   sub-problems first) over a private `.Lcf_ts_serial_N` helper that still
   receives `pass_tail_accum_loop` (`fib.ts`: 124.71 → 23.92 ms, **5.21×**).

See [`typescript-codegen.md`](typescript-codegen.md) for the full CFabric vs Bun
benchmark matrix.

---

## 10. References

- Banerjee, U. *"Dependence Analysis for Supercomputing"*, Kluwer, 1988 —
  the affine index tests that R1 restricts to a constant-coefficient form.
- Allen, R.; Kennedy, K. *"Optimizing Compilers for Modern Architectures"*,
  Morgan Kaufmann, 2001, ch. 3–5 — `doall` detection, privatisation, reduction
  recognition.
- [`architecture.md` §5](architecture.md#5-execution-model-why-there-is-no-tiering) —
  why the compiler itself is not parallelized: at 0.29 ms there is nothing to
  amortize or overlap.
