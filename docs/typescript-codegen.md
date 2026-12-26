# TypeScript native code generation

On the [code generation probes](../bench/ts/codegen.ts), the largest gains came
from keeping scalar values out of the boxed runtime. The 17 emitted bodies
(including one callback) shrank from 4,216 to 1,736 bytes on ARM64 and from
4,456 to 2,160 bytes on x86-64. The most useful remaining target is the dynamic
array loop. It still makes 14 direct helper calls per successful iteration.
For objects and `any` values, including what got slower and what is left to do,
see [Objects, properties and boxed values](#objects-properties-and-boxed-values).

## From TypeScript to machine instructions

1. [ts.c](../src/frontend/ts/ts.c) registers files and callable signatures,
   then lowers each body. [declarations.inc](../src/frontend/ts/declarations.inc)
   sets up the parameters and return type. The body scan also flags possible
   writes and records names that might occur in a callback. The registration
   scan only marks real method/function bodies as closures, so nested
   `if`/`for`/`while` blocks keep their locals unboxed.
2. [values.inc](../src/frontend/ts/values.inc) associates a type with each IR
   wire. Numbers use binary64, booleans use integer wires and strings use
   pointers to reference-counted UTF-16 data. Arrays and dynamic values use
   `CfTsAny`. Converting a number to `any` allocates a box. Reads of managed
   values can add retain and release calls. Inspect `ARG` and `EXTERN_CALL`
   together to see where this happens.
3. [native_batches.inc](../src/frontend/ts/native_batches.inc) saves complete
   bodies when the wire table fills. The [shared code generator](../src/ir/codegen.c)
   optimizes the netlist, [allocates registers](../src/ir/pnr.c) and emits
   [ARM64](../src/arch/bitstream_arm64.c) or [x64](../src/arch/bitstream_x64.c).
   A local `FFLOP_RD` or `FFLOP_WR` can cost zero machine instructions. Inspect
   the final assembly for loads, stores, argument moves and saved registers.
4. The [runtime catalog](../src/ir/rt_caps.c) supplies C bodies for the
   helpers. A single call can hide allocation, string conversion and further
   calls. Measure the caller and the linked program separately.

## Measurements

Compared compiler revisions `fdc2ef7f` and `704578d2` with the same input from
`0202f17a`. Both columns of sizes use `--emit-only --size-report` with default
optimizations. Counts include alignment and any constant data attributed to
each function. Calls are static `EXTERN_CALL` sites in the named body. They
exclude work inside helpers and separately compiled callbacks.

| Probe | ARM64 bytes before → after | x64 bytes before → after | Helper sites before → after |
|---|---:|---:|---:|
| `add` | 16 → 16 | 32 → 32 | 0 → 0 |
| `equal` | 32 → 20 | 48 → 32 | 0 → 0 |
| `truth` | 124 → 40 | 144 → 80 | 3 → 0 |
| `choice` | 164 → 36 | 176 → 64 | 4 → 0 |
| `branch` | 32 → 32 | 48 → 48 | 0 → 0 |
| `sumFor` | 72 → 48 | 128 → 96 | 0 → 0 |
| `identity` | 104 → 48 | 112 → 48 | 3 → 1 |
| `textLength` | 324 → 16 | 304 → 80 | 11 → 0 |
| `field` | 272 → 116 | 256 → 112 | 9 → 3 |
| `element` | 272 → 64 | 256 → 64 | 9 → 1 |
| `plus` | 272 → 160 | 256 → 160 | 9 → 5 |
| `sumArray` | 340 → 180 | 400 → 224 | 9 → 3 |
| `sumClosure` | 1,332 → 340 | 1,360 → 368 | 49 → 10 |
| `sumDynamic` | 712 → 472 | 720 → 528 | 24 → 16 |
| `respond` in [JSON-RPC](../examples/ts/json-rpc.ts) | 2,188 → 1,484 | 2,064 → 1,472 | 80 → 56 |

In a macOS ARM64 `--exe` build, `respond` went from 1,240 to 824 bytes.
Both JSON responses matched byte for byte. Mach-O `__text` went from 32,120
to 31,984 bytes, while the file grew from 88,072 to 88,200 bytes. Hosted calls,
runtime code and link metadata affect the final size.

The [C host](../bench/ts/codegen.c) ran on an Apple M1 Max under macOS.
These are the medians of three runs of each shared library. Each run warms
up once and takes the median of nine checked samples. The host builds the
100,000-element boxed array before timing. x64 was cross-emitted and inspected
only. Small differences near one nanosecond are within run-to-run variation.

| Probe | Unit | Before (ns) | After (ns) |
|---|---|---:|---:|
| `choice` | call | 20.23 | 1.30 |
| `branch` | call | 1.32 | 1.29 |
| `truth` | call | 19.96 | 1.31 |
| `textLength` | call | 59.53 | 1.28 |
| `sumFor` | iteration | 1.04 | 0.98 |
| `sumWhile` | iteration | 0.97 | 0.97 |
| `sumClosure` | iteration | 61.14 | 0.99 |
| `sumArray` | iteration | 619.56 | 4.79 |
| `sumDynamic` | iteration | 729.45 | 82.05 |

## What removed work

- **Array indexing.** The original `sumArray` retained the receiver, boxed
  the index, looked up the property, released both inputs, checked the result
  and released it. The lookup formatted the number as a string and parsed
  the array index again. [Member access](../src/frontend/ts/calls.inc) now
  passes numeric and string keys directly. For a direct numeric destination
  the runtime checks the array tag, range, integrality, bounds and element
  type, then reads the number while the array owns it. Misses still use
  ordinary property lookup, including prototypes. `-0` indexes element zero.
  Fractional, negative, nonfinite and out-of-range keys avoid the integer cast
  until safe.
- **Ownership.** The native ABI borrows arguments and transfers ownership of
  returned strings. A read-only body can skip the entry retain and exit
  release. A local can also stay borrowed across a simple property read.
  Evaluating `a[(a = [9], 0)]` has to keep the original receiver alive.
  The fast path rejects intervening writes, calls and branches.
- **Closures.** Previously even `const f = () => 1` put mutable `n`, `s` and
  `i` into cells. Five reads and two writes cost 21 helper calls per trip.
  The [registration scan](../src/frontend/ts/lexer.inc) conservatively filters
  scalar names before [allocating cells](../src/frontend/ts/closures.inc).
  Possible captures still share storage. Hash collisions keep extra cells.
  The ten remaining helper sites in `sumClosure` are outside the loop.
- **Scalars.** [Expressions](../src/frontend/ts/expressions.inc) keep matching
  number and boolean conditional arms in typed slots for annotated locals
  and returns. Mixed arms retain dynamic checks. Strict numeric equality
  uses one comparison. Ordered `abs(x) > 0` rejects NaN and both signed zeros.
  String truth and length use the stored count of UTF-16 code units.
- **Control flow and calls.** [Counted loops](../src/frontend/ts/statements.inc)
  now fall through from the test to the body and from the body to the
  increment. This removes two unconditional jumps per trip. The allocator
  also skips integer result copies for unused external calls on ARM64 and x64,
  including void releases.

## What to optimize next

1. **Specialize dynamic array loops with runtime guards.** `sumDynamic`
   executes five helper calls at the test and nine in the body. An array
   tag check can enable a direct length read. Guard numeric elements before
   replacing dynamic addition. Preserve string concatenation, missing
   properties and changes to length through aliases. Hoist length only with
   proof that the loop cannot change it.
2. **Reduce values live across calls.** In `sumArray` the x64 loop went from
   six frame reads and three writes to four reads and two writes. The result
   now stays in an XMM register. Both versions report one spill. The final
   spill is on exit across the array release. The ARM64 loop has no frame
   accesses in either version, and its shared-library frame fell from 112 to
   96 bytes. Track writes per parameter so an unrelated loop increment
   need not force ownership of the array. Check aliasing and every exit.
3. **Fuse ordered comparisons with branches late.** The ARM64 loop still
   uses `fcmp / cset / tbz`. x64 uses `ucomisd / seta / movzbl / and / test / je`.
   Preserve unordered behavior when branching on false. An experiment
   removing the boolean mask before branch sinking let a bounded
   `while (i < n)` enter with NaN. Keep the NaN and signed-zero cases in
   [the native tests](../tests/frontends/ts/test_ts.py) when changing this.
4. **Avoid ABI shuffles and stale runtime dependencies.** ARM64 `add`
   copies both FP inputs before the add. x64 emits three register moves.
   Prefer incoming registers until the first actual clobber. Also track
   runtime imports after dead calls are removed. A standalone `s.length`
   body now has one load and no calls on ARM64, but `-c` still sees the
   earlier registration of the string retain helper.

## Comparison with Bun

[`bench/ts/matrix.py`](../bench/ts/matrix.py) (`make bench-ts`) compares CFabric
with Bun 1.5 on ARM64 in two parts:

1. The [`codegen.ts`](../bench/ts/codegen.ts) micro-probes: CFabric emits a
   shared library called by [`codegen.c`](../bench/ts/codegen.c); Bun runs
   [`codegen_bun.ts`](../bench/ts/codegen_bun.ts) as source and as
   `--compile` and `--compile --aot` executables.
2. Seven full programs in [`bench/ts/programs/`](../bench/ts/programs) covering
   recursion, floating point, sieve/arrays, sorting, JSON, BigInt and strings.

Probe values are medians of 5 process runs (each run warms up once and reports
the median of 9 checked samples). Program build timings are medians of 3 runs
and execution timings are medians of 7 runs; execution subtracts each mode's
`examples/ts/hello.ts` startup baseline (fastest of 15 interleaved rounds:
CFabric 2.85 ms, Bun run 11.90 ms, Bun `--compile` 11.49 ms, Bun
`--compile --aot` 10.87 ms). All four modes produce byte-identical output on
all seven programs. Full raw output and the gap ranking:
[`bench/ts/results.txt`](../bench/ts/results.txt).

### Probe execution (ns per call or iteration)

| Probe | Unit | **CFabric** | **Bun run** | **Bun `--compile`** | **Bun `--compile --aot`** |
| :--- | :---: | ---: | ---: | ---: | ---: |
| `choice` | call | 1.29 | 1.13 | 1.13 | **0.61** |
| `branch` | call | 1.29 | 1.13 | 1.14 | **0.63** |
| `truth` | call | 1.29 | 0.67 | 0.65 | **0.36** |
| `textLength` | call | 1.29 | 0.33 | 0.33 | **0.04** |
| `sumFor` | iteration | **0.25** | 0.33 | 0.33 | 0.32 |
| `sumWhile` | iteration | **0.25** | 0.32 | 0.33 | 0.33 |
| `sumClosure` | iteration | **0.26** | 0.39 | 0.39 | 0.33 |
| `sumArray` | iteration | 0.12 | 0.66 | 0.68 | **0.10** |
| `sumDynamic` | iteration | 0.12 | 0.49 | 0.49 | **0.10** |

The probe library alone builds in **88 ms** (198 KB) for CFabric; Bun's probe
artifacts are 139 MB (`--compile`) and 54 MB (`--aot`).

### Program build time (ms, median of 3)

| Program | **CFabric `--exe`** | Bun `--compile` | Bun `--compile --aot` |
| :--- | ---: | ---: | ---: |
| `bigint` | **41.96** | 172.73 | 128.45 |
| `fib` | **41.10** | 226.72 | 224.09 |
| `json` | **41.75** | 214.94 | 171.93 |
| `mandelbrot` | **41.05** | 193.29 | 143.94 |
| `primes` | **36.03** | 220.66 | 90.14 |
| `sort` | **36.56** | 148.79 | 259.35 |
| `strings` | **35.64** | 180.58 | 117.36 |

CFabric's full-executable builds are **36–42 ms**, roughly 3.5–6.4× faster than
Bun's 149–227 ms (`--compile`); Bun `--aot` ranged 90–259 ms in this run. (The
earlier 1.0–1.3 s figure came from `cf_rt_core_symbols_text()` rescanning the
catalog for each runtime symbol; indexing function definitions once removed
that bottleneck.)

### Program binary size (bytes)

| Program | **CFabric `--exe`** | Bun `--compile` | Bun `--compile --aot` |
| :--- | ---: | ---: | ---: |
| `bigint` | **172,120** | 139,496,658 | 53,452,642 |
| `fib` | **172,056** | 139,496,658 | 53,271,010 |
| `json` | **190,216** | 139,496,658 | 53,535,202 |
| `mandelbrot` | **172,096** | 139,496,658 | 53,271,010 |
| `primes` | **172,664** | 139,496,658 | 53,436,130 |
| `sort` | **172,824** | 139,496,658 | 53,667,298 |
| `strings` | **172,216** | 139,496,658 | 53,436,130 |

CFabric executables are **172–190 KB**; Bun embeds its runtime at **53 MB**
(`--aot`) or **139 MB** (`--compile`, ~280–810× larger).

### Program execution time (ms, startup-subtracted)

| Program | **CFabric** | **Bun run** | **Bun `--compile`** | **Bun `--compile --aot`** |
| :--- | ---: | ---: | ---: | ---: |
| `bigint` | **1.79** | 10.95 | 11.64 | 6.59 |
| `fib` | 130.52 | 214.30 | 213.24 | **107.22** |
| `json` | 21.45 | 19.85 | 19.99 | **16.78** |
| `mandelbrot` | **27.26** | 61.93 | 61.91 | 41.99 |
| `primes` | **1.41** | 4.22 | 4.52 | 2.62 |
| `sort` | 6.02 | 7.67 | 7.52 | **2.91** |
| `strings` | 6.25 | 9.78 | 9.93 | 6.25 |

Across these optimization rounds (including 128-bit ARM64 NEON / x86-64 SSE2
vectorization in TypeScript), CFabric beats Bun `run` and Bun `--compile` on
**6 / 7 programs** (`bigint`, `fib`, `mandelbrot`, `primes`, `sort`, `strings`)
and all **5 / 5 loop micro-probes**, and beats or ties Bun `--compile --aot`
outright on **4 / 7 programs** (`bigint` 0.27×, `mandelbrot` 0.65×,
`primes` 0.54×, `strings` 1.00×) and
**3 / 5 loop micro-probes** (`sumFor`, `sumWhile`, `sumClosure` at 0.25–0.26
ns/iter), while driving `sumDynamic` from **8.52 → 0.12 ns/iter** (71×) and `sumArray`
from **2.02 → 0.12 ns/iter** (16.8×):

- **ARM64 FP shrink-wrapping & FP tail-accumulator loopification**
  ([bitstream_arm64.c](../src/arch/bitstream_arm64.c),
  [opt_sroa.inc](../src/ir/opt_sroa.inc), [pnr.c](../src/ir/pnr.c)): emits
  base-case `OP_BR_FCMP` guards before frame setup, converts pure additive
  `TY_F64` binary self-recursion (`fib(n-1) + fib(n-2)`) into a rotated
  accumulator loop recursing on the larger step (`n - 2`) and looping on
  `n - 1`, and fixes 64-bit double register allocation in `pnr.c` so ARM64/x64/
  RV64/s390x no longer skip odd FP registers.
- **Unboxed 64-bit masked `bigint` locals (`TS_TYPE_BIGINT_U64`) & fast BigInt runtime**
  ([bigint.h](../src/runtime/bigint/bigint.h),
  [ts_bigint.c](../src/runtime/ts/ts_bigint.c),
  [expressions.inc](../src/frontend/ts/expressions.inc),
  [statements.inc](../src/frontend/ts/statements.inc),
  [values.inc](../src/frontend/ts/values.inc)): promotes `let` locals whose
  reads/writes stay masked by `0xffffffffffffffffn` to native 64-bit integer
  registers (eliminating all heap allocations and calls inside `hash()`), skips
  `retain`/`release` on immortal BigInt literals and borrowed operands, adds
  `bi_new_small()`, and adds 64/128-bit fast paths in `bi_multiply`,
  `bi_bitwise`, and `bi_shift`.
- **Packed dense `number[]` / `boolean[]` arrays, loop hoisting & `TS_TYPE_INT` loop versioning**
  ([ts_value.h](../src/frontend/ts/ts_value.h),
  [gen_ts_core_prelude.py](../tools/gen_ts_core_prelude.py),
  [rt_caps.c](../src/ir/rt_caps.c), [ts_object.c](../src/runtime/ts/ts_object.c),
  [lexer.inc](../src/frontend/ts/lexer.inc),
  [calls.inc](../src/frontend/ts/calls.inc),
  [updates.inc](../src/frontend/ts/updates.inc),
  [statements.inc](../src/frontend/ts/statements.inc)): stores homogeneous dense
  arrays in contiguous `double[]` / `unsigned char[]` buffers, borrows
  unmodified array parameters (excluding subscript writes like `data[i] = ...`),
  hoists dense `(base, len)` pointers across call-free loops, and speculatively
  versions small call-free loops to unboxed `int64_t` indices/bounds
  (`TS_TYPE_INT`), falling back to IEEE-754 `double` on fractional/NaN/large
  inputs. Also eliminates dead statement-assignment `retain`/`release` pairs
  and inlines `int32` bitwise ops (`>>`, `<<`, `>>>`, `&`, `|`, `^`, `~`).
- **JSON parse/stringify & dynamic `any + number` fast paths**
  ([ts_json.c](../src/frontend/ts/ts_json.c), [rt_caps.c](../src/ir/rt_caps.c),
  [declarations.inc](../src/frontend/ts/declarations.inc),
  [calls.inc](../src/frontend/ts/calls.inc),
  [expressions.inc](../src/frontend/ts/expressions.inc)): parses dense numeric
  JSON arrays directly into persistent pooled `cf_ts_dense_agg_pool` buffers,
  caches short JSON keys/strings immortally (bounded to 512 slots), parses
  booleans and binary-exact short decimals inline, returns unboxed `CfTsString*`
  from `__cf_ts_json_stringify_text` for guaranteed-defined arguments with
  single-pass key/value quoting, inlines top-level immutable `const` string
  globals as `OP_STR_ADDR`, and fast-paths `TS_TYPE_ANY + TY_F64` without
  boxing the numeric RHS.

- **128-bit ARM64 NEON / x86-64 SSE2 vectorization in TypeScript**
  ([cfabric_ir.h](../src/ir/cfabric_ir.h), [pnr.c](../src/ir/pnr.c),
  [bitstream_arm64.c](../src/arch/bitstream_arm64.c),
  [bitstream_x64.c](../src/arch/bitstream_x64.c),
  [statements.inc](../src/frontend/ts/statements.inc),
  [rt_caps.c](../src/ir/rt_caps.c)): wires TypeScript dense-array reductions
  (`sumArray`, `sumDynamic`, `json` `values`) into 4×-unrolled `VEC_F64x2`
  NEON loops (`OP_VLOAD` + `OP_VADD` + `OP_VHSUM`), vectorizes counting sum
  loops (`sumFor`, `sumWhile`, `sumClosure`) with 2×-unrolled `VEC_F64x2`
  (`OP_VPACK2`), adds bit-exact 2-wide `VEC_F64x2` NEON (`OP_VPACK2`,
  `OP_VFCMP_LE`, `OP_VANY`) for independent escape-time double loops
  (`mandelbrot`), bulk-fills `boolean[]` `push(const)` loops via
  `__cf_ts_array_push_fill_bool` (`memset`) and NEON `OP_VSTORE`/`OP_VCMPEQZ`+
  `OP_VPADAL`, and allows nested inner loops (`primes`, `mandelbrot`) to
  version their loop-local counters to `TS_TYPE_INT`. Disabled when
  `CF_NO_SIMD=1`.
- **Automatic multi-threaded parallelization (`--parallel[=N]`)**
  ([parallel.inc](../src/frontend/ts/parallel.inc),
  [statements.inc](../src/frontend/ts/statements.inc),
  [declarations.inc](../src/frontend/ts/declarations.inc)): outlines pure,
  call-free, allocation-free nested numeric `for` reduction loops (cyclic
  32-chunk dynamic work-stealing, composing with 2-wide NEON inside workers)
  and pure `TY_F64` binary self-recursion (6-level LPT-sorted 64-task
  expansion over a loopified serial helper) into `__cf_par_N` cores verified
  by `cf_opt_validate_parallel()` and dispatched via `cf_run_parallel()` in
  both JIT and standalone `--exe` builds. On Apple Silicon ARM64, `--parallel`
  cuts `fib` from **124.71 → 23.92 ms** (5.21×) and `mandelbrot` from
  **24.72 → 4.87 ms** (5.08×) with byte-identical stdout.

The remaining gaps vs fastest Bun are `sort` 2.07×, `json` 1.28×, `fib` 1.22×,
and `strings` 1.00×, while CFabric is faster than every Bun mode on `bigint`
(0.27×), `primes` (0.54×), and `mandelbrot` (0.65×). Note also that the
`choice`, `branch`, `truth`, and `textLength` probes are pinned near 1.29
ns/call in CFabric by the C-host → shared-library call boundary in `codegen.c`,
whereas Bun inlines them.

## Objects, properties and boxed values

This section covers the work from `b43e36b1` to `bb2b69e7` (2026-12-22): code
that handles `any` values, objects and strings in loops, where CFabric was
furthest behind Bun. It lists what helped, what did not, and what got slower.

### How objects are stored

[`ts_value.h`](../src/frontend/ts/ts_value.h) defines the layout. An object is
192 bytes, three cache lines, and a static check in `ts.c` keeps it so.

- A property entry is 24 bytes: key, an 8-byte slot, index, flags and
  `numeric`. The slot holds a number itself when `numeric` is set, otherwise a
  pointer to a box. `numeric` is 2 in a frozen object, so that compiled writes
  leave it alone.
- The first four entries are inside the object. The first line holds all that
  a read of the first property needs. Larger objects move their entries to an
  allocation.
- `shape`, next to the tag, is a number for the keys, their order, which
  values are numbers and whether the entries are inside. Equal shapes mean
  that a property is in the same place. It is computed when a property access
  first needs it.

At `bb2b69e7`, each property access had a site with the last four shapes it saw
and the place of the property in each. Compiled code loads tag and shape as one
word and compares it once. In a loop the last shape and place stay in registers
(up to 16 accesses per outermost loop), so a hit costs two loads: that word and
the value. A miss tries the first two entries of the site inline. The runtime
tries all four, then searches the keys. See [dynamic property reads](#dynamic-property-reads)
for the current cache layout and computed keys.

### Rules for changes to the runtime

- Anything that changes the keys, their order, flags or the kind of a value
  must set `shape` to 0. A stale shape makes compiled code read the wrong
  memory without any error.
- Never read `slot.box` without checking `numeric`. `cf_ts_slot_box` and
  `cf_ts_slot_set` take the owning collection so that they can reset the shape.
- An object has no shape (0) if it has more than 64 properties, a key that is
  not immortal, or a property with flags, which includes accessors. There are
  at most 1,024 shapes in a program. Without a shape every access is a call.
- Shapes are never freed, so what a loop keeps in registers stays valid.

### Results

Executables on an Apple M1 Max, best of 7 runs (4 for the last three rows), in
ms **including startup**, which is about 3 ms for CFabric and 18 ms for Bun
1.2.17 running the source. The outputs are identical. x64 was only checked for
correctness, in an emulated container; it has no timings.

| Program | `b43e36b1` | `62556d72` | `bb2b69e7` | Bun |
|---|---:|---:|---:|---:|
| 4M × `os[i].x += 1` | 202.5 | 200.2 | **14.4** | 26.2 |
| 100M × `a[i].x` over 1,000 objects | 899.1 | 345.5 | **142.6** | 156.0 |
| 100M × `gs[i % 6] === "patch"` | 975.5 | 202.7 | **215.0** | 249.7 |
| 60M × `if` chain and `switch` on strings | 3839.8 | 379.9 | 365.2 | **344.0** |
| 1M × literal with 6 properties | 93.1 | 70.5 | 37.2 | **25.2** |
| 18M × `os[i].x`, three shapes | 370.4 | 210.0 | 116.2 | **68.3** |
| 4M × `any` function returning `o.x` | 84.2 | 38.7 | 56.2 | **25.3** |
| JSON round trip, 2,000 records × 150 | 235.6 | 238.0 | 230.1 | **136.3** |
| 3M × literal with 3 properties | 199.1 | 165.2 | 82.5 | **27.0** |
| 2M × `new P(i, 1)` and a method call | 505.2 | 476.2 | 451.3 | **25.9** |

Summing one numeric field, in ns per read with startup subtracted:

| Objects | CFabric | Bun |
|---|---:|---:|
| 50 | **1.27** | 1.35 |
| 500 | **1.26** | 1.45 |
| 1,000 | 1.44 | 1.43 |
| 2,000 | 1.47 | 1.44 |
| 8,000 | 1.52 | 1.45 |
| 50,000 | 2.96 | **1.47** |

### What we learned

- **Count loads per object, not bytes.** A model of the read loop took 2.2 ns
  with separate checks of length, key and kind, and 1.2 to 1.3 ns with one
  shape comparison, both at 1,000 to 8,000 objects of the same size. This is
  why the shape replaced the checks.
- **NEON does not help here.** Each object is behind its own pointer, and
  gathering fields costs the same loads. It pays off for packed arrays.
  Alignment to cache lines and fewer loads did help.
- **Avoid making the box instead of making it faster.** `split` values carry a
  number and a possible box in separate slots until something needs the box.
  Updating numbers in place took `os[i].x += 1` from 246 to 18 ms.
- **Keep slow paths out of the loop.** Blocks marked cold go after the
  function, and what only they need is computed there. The code that decides
  about inlining must not count them.
- **Keep the state of a loop with the loop.** The registers for sites are
  reserved before the outermost loop. Storing that reservation in the parser
  broke as soon as a function was compiled while a loop was open. It is now
  part of the loop's own record.
- **Do not use the register cache outside loops.** In a function without a loop
  it starts empty at every call, so each access missed first. The string
  `switch` benchmark took 1,119 ms that way, and 366 ms reading the site
  from memory.
- **One cached shape is not enough.** With two per site, the program with three
  shapes was slower than before (354 against 247 ms with the JIT). Four fixed
  it (153 ms).
- **Bytes in the data arena can leak between units.** Initial values of sites
  written for the program reached the runtime unit on x64 and crashed it.
  Clearing the arena for every new IR broke linking of several C files; the fix
  (`89965277`) clears it where a unit's data is captured.

### What got slower

| Case | Before → after | Since | Cause |
|---|---:|---|---|
| Numeric property read into an `any` result | 38.7 → 56.2 ms | `10a71eb9` | The number has no box any more, so every read allocates one and frees it later |
| Strings read from a boxed array | 202.7 → 215.0 ms | `10a71eb9` | Every element read also loads and tests `numeric` |

"Before" is `62556d72`. Both are still faster than at `b43e36b1`, and the second
is still faster than Bun. Objects with one or two properties also take more
memory than they need, since each has room for four. That is the likely reason,
not yet confirmed, for the loss at 50,000 objects, where they no longer fit in
the cache.

### Gaps at `bb2b69e7`

The first three motivated the [follow-up below](#scalar-replacement-and-field-reads).

1. **Class instances (17×).** Constructors store each field with
   `__cf_ts_object_set`, and methods read `this.x` through calls, box the
   number and multiply boxes with `__cf_ts_arithmetic`. Property code is inlined
   only within loops, and these bodies have none. The shape of `new P()` and
   the types of declared fields are known when compiling: allocate the object
   with its final shape, and use fixed offsets with a check of the shape.
2. **Object literals (3×).** About half of the samples were in
   `cf_ts_box_free`. Objects that do not leave the loop body need no
   allocation; the others need a shorter release for objects without boxes.
3. **Numbers returned as `any` (2.2×).** Return a number and a box separately,
   as `split` values do within a function, or inline such small functions.
4. **Large sets of objects (2× at 50,000).** Allocate room for as many
   properties as the literal has and move rarely used fields out.
5. **Several shapes at one access (1.7×).** Only two were tested inline.
   [Dynamic property reads](#dynamic-property-reads) now keep the number
   unboxed when the runtime finds the property, too.
6. **JSON (1.7×).** Unchanged by this work. Records with the same keys could
   reuse the shape of the previous one, and their keys could be compared with
   the expected ones instead of being looked up. Profile it first: static
   functions have no symbols in executables, so samples are attributed to
   whatever symbol precedes them.

### Scalar replacement and field reads

The original object probes were not checked in. These three new probes
reconstruct the workloads. Compare the columns within this table, since the
sources and timing method differ from the earlier measurements.

On an Apple M1 Max running macOS with Bun 1.2.17, median elapsed milliseconds
including startup, seven interleaved runs after one warm-up per command.
Both CFabric columns use `--exe` with the same backend. The baseline uses
the TypeScript frontend from `abe3b33d`. All outputs matched byte for byte.

| Probe | Before | After | Bun source | Bun compiled |
|---|---:|---:|---:|---:|
| [2M points and squared lengths](../bench/ts/classes.ts) | 453.24 | 6.98 | 36.80 | 21.49 |
| [3M three-field literals](../bench/ts/literals.ts) | 70.25 | 8.44 | 36.90 | 22.40 |
| [4M calls returning a field as `any`](../bench/ts/field.ts) | 45.31 | 9.37 | 33.28 | 18.24 |

Startup accounts for much of the lead over Bun. To estimate the cost of
each additional iteration, the harness also runs ten times as many iterations
and divides the difference between medians by the extra iteration count.
At `48839ec5` the class and literal loops were effectively tied. Bun won the
field loop, where CFabric checked the shape and added a double each time.
The [next optimization](#exact-sums-of-invariant-fields) removes that loop
when the sum is exact.

| Probe | CFabric ns/iteration | Bun source | Bun compiled |
|---|---:|---:|---:|
| Classes | 1.243 | 1.235 | 1.261 |
| Literals | 1.232 | 1.259 | 1.223 |
| Field | 1.241 | 0.517 | 0.521 |

- [Scalar replacement](../src/frontend/ts/scalar_objects.inc) maps numeric
  constructor arguments to fields in enumeration order. For a loop local
  used only for known reads and simple arithmetic methods, the fields live
  in floating-point slots. A method called directly on a fresh instance can
  use the same path. The class and literal probes have no calls in `sum`
  on ARM64 or x64. Keeping the checked integer loop counter for eligible
  constructors also removed a floating-point increment from the fast loop.
- An escaping instance still gets a real object, initialized with the literal
  layout and its class prototype. Aliases, writes and captures require that
  identity. Derived classes, computed fields, effectful initializers and
  accessors on assigned fields keep ordinary construction. A source file
  containing `defineProperty` or `defineProperties` conservatively disables
  the class shortcut across the program because a prototype setter could
  intercept the initial writes.
- [Direct calls](../src/frontend/ts/calls.inc) in loops to a one-argument
  function whose entire body is `return o.x` can expose the read to the
  caller's shape checks. A numeric hit can feed arithmetic directly.
  Other values and lookup misses still use the existing property paths.
  Indirect calls and general `any` returns keep the boxed ABI.

Run `python3 bench/ts/objects.py` from the repository root with Bun and a
built compiler. Add `--baseline /path/to/old/cfabric` for the before column.
The [native tests](../tests/frontends/ts/test_ts.py) check both target
netlists and exercise identity, field order, mutation, captures and getters.

### Exact sums of invariant fields

The [field probe](../bench/ts/field.ts) reads the same number on every
iteration. On ARM64 and x64 the [loop lowering](../src/frontend/ts/statements.inc)
can replace `s += field(o)` with `s += (n - i) * value` and advance `i` to
`n`. The same rule handles a direct property read or an unchanged numeric
local. The body must contain only that addition and the counter increment.

- Use the checked integer loop with a unit increment and at least eight
  iterations. Empty loops never touch the receiver.
- For a field, [probe](../src/ir/rt_caps.c) an own numeric data property
  once. A getter, inherited property or missing key takes the usual path
  without running any user code during the probe.
- Require integer operands and `abs(s) + abs((n - i) * value) < 2^53`.
  This bounds every intermediate sum, even when the signs differ. Keep
  the operands as doubles to preserve signed zero. If any check fails,
  run the original loop in order. Ten additions of `0.1`, for example,
  still produce `0.9999999999999999`.

On the same M1 Max, the 4M executable went from 9.45 ms to 4.32 ms,
including startup. Compiled Bun took 18.36 ms. At 40M, CFabric took
4.59 ms and compiled Bun took 36.89 ms. The difference between the two
CFabric times is dominated by startup noise.

The [C host](../bench/ts/field.c) times complete calls to `sum` in a
shared library. It warms up, adjusts the batch size, varies the count by
up to 15 and checks every result. These are medians of nine batches.

| Requested iterations | Before | After |
|---|---:|---:|
| 4 million | 4.92 ms/call | 23.05 ns/call |
| 40 million | 49.53 ms/call | 23.00 ns/call |

The old cost was about 1.24 ns per iteration. The new path does constant
work, so dividing its time by the requested count would give a misleading
estimate of the cost of a property read. To reproduce on macOS, run

```sh
out=$(mktemp -d)
./cfabric -shared -o "$out/field.dylib" bench/ts/field.ts
cc -std=c11 -O2 -Wall -Wextra -Werror -Iinclude bench/ts/field.c \
    "$out/field.dylib" -o "$out/field"
"$out/field"
```

### Dynamic property reads

The [property probes](../bench/ts/properties.ts) sum different values from
an array of objects. Every iteration reads a property and adds it to the
running total in source order. The constant-time sum above cannot apply.

On an Apple M1 Max with Bun 1.5.0, median elapsed milliseconds including
startup over seven interleaved runs after one warm-up. Both CFabric builds
used `--exe`. All four commands printed identical results for each probe.

| Read | Objects | Layouts | `e7a92b8a` | After | Bun source | Bun compiled |
|---|---:|---:|---:|---:|---:|---:|
| `rows[i].x` | 1,200 | 1 | 39.41 | 39.02 | 66.77 | 52.02 |
| `rows[i].x` | 1,200 | 2 | 56.53 | 55.18 | 79.36 | 64.18 |
| `rows[i].x` | 1,200 | 3 | 160.14 | 66.43 | 99.16 | 83.85 |
| `rows[i].x` | 1,200 | 4 | 213.04 | 67.84 | 83.97 | 68.07 |
| `rows[i].x` | 1,200 | 5 | 669.06 | 72.08 | 100.92 | 86.41 |
| `rows[i].x` | 50,000 | 1 | 64.91 | 63.06 | 66.49 | 52.08 |
| `rows[i][key]` | 1,200 | 1 | 91.99 | 10.95 | 37.81 | 22.61 |
| `rows[i][key]` | 1,200 | 3 | 93.31 | 14.23 | 40.22 | 25.64 |

Named reads run 24 million times. Computed reads run 3,999,600 times
with a string parameter. Run `python3 bench/ts/objects.py --properties`
and optionally add `--baseline /path/to/old/cfabric`.

- The [cache](../src/frontend/ts/ts_value.h) keeps the first three shapes
  at fixed offsets. The low two bits of each further shape select one of
  four buckets. [Generated code](../src/frontend/ts/values.inc) checks the
  full tag and shape before using an offset. A collision replaces just one
  bucket. Testing all four old entries inline helped three layouts but
  still evicted an entry on every read with five cyclic layouts.
- A named site costs 112 bytes of static data, up from 64. Computed reads
  using a local string in a loop use 120 bytes. These sites check the
  current key by identity or UTF-16 contents every time, including after a
  getter re-enters the function. They only remember immortal strings.
  Changing the key invalidates all offsets at that site.
- On a miss, the [runtime](../src/ir/rt_caps.c) can lend the caller an own
  data property for an immediate load. This avoids allocating a numeric
  box even for objects that have no shape. Accessors, inherited properties
  and missing keys still use ordinary lookup.
- Large scans still trail compiled Bun. Reducing the inline capacity from
  four fields to two shrank objects from 192 to 144 bytes. In a separate
  trial it helped at 50,000 objects but slowed the 1,200-object single-layout
  case from 39 to 54 ms and pushed three-field objects into a separate
  allocation. The object layout stays unchanged.

## Reproduce

Run from the repository root with a built compiler. For a baseline comparison,
use the same probe files with both compilers. Keep the output mode fixed.

```sh
make
out=$(mktemp -d)
for arch in arm64 x64; do
    ./cfabric --arch="$arch" --netlist --size-report --emit-only \
        bench/ts/codegen.ts 2>"$out/$arch.net"
done
./cfabric --arch=x64 --emit-only --disasm bench/ts/codegen.ts 2>"$out/x64.hex"
./cfabric --exe --size-report -o "$out/rpc" examples/ts/json-rpc.ts
"$out/rpc"
```

```sh
make bench-ts
```

For the macOS host timings and disassembly, continue in the same shell.

```sh
./cfabric -shared -o "$out/codegen.dylib" bench/ts/codegen.ts
cc -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc \
    bench/ts/codegen.c "$out/codegen.dylib" -o "$out/bench"
"$out/bench"
objdump -d "$out/codegen.dylib" > "$out/arm64.s"
size -m "$out/rpc"
```
