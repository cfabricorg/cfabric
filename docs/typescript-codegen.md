# TypeScript native code generation

On the [code generation probes](../bench/ts/codegen.ts), the largest gains came
from keeping scalar values out of the boxed runtime. The 17 emitted bodies
(including one callback) shrank from 4,216 to 1,736 bytes on ARM64 and from
4,456 to 2,160 bytes on x86-64. The most useful remaining target is the dynamic
array loop. It still makes 14 direct helper calls per successful iteration.

## From TypeScript to machine instructions

1. [ts.c](../src/frontend/ts/ts.c) registers files and callable signatures,
   then lowers each body. [declarations.inc](../src/frontend/ts/declarations.inc)
   sets up the parameters and return type. The body scan also flags possible
   writes and records names that might occur in a callback.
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
the median of 9 checked samples). Program build and execution values are
medians of 3 runs; execution subtracts each mode's `examples/ts/hello.ts`
startup baseline (CFabric 5.56 ms, Bun run 16.66 ms, Bun `--compile` 16.37 ms,
Bun `--compile --aot` 15.54 ms). All four modes produce byte-identical output on
all seven programs. Full raw output and the gap ranking:
[`bench/ts/results.txt`](../bench/ts/results.txt).

### Probe execution (ns per call or iteration)

| Probe | Unit | **CFabric** | **Bun run** | **Bun `--compile`** | **Bun `--compile --aot`** |
| :--- | :---: | ---: | ---: | ---: | ---: |
| `choice` | call | 2.05 | 1.78 | 1.78 | **0.96** |
| `branch` | call | 2.05 | 1.79 | 1.78 | **0.96** |
| `truth` | call | 2.05 | 1.02 | 1.02 | **0.58** |
| `textLength` | call | 2.05 | 0.51 | 0.51 | **0.07** |
| `sumFor` | iteration | 1.54 | 0.51 | 0.51 | **0.51** |
| `sumWhile` | iteration | 1.54 | 0.52 | 0.52 | **0.51** |
| `sumClosure` | iteration | 1.54 | 0.61 | 0.62 | **0.51** |
| `sumArray` | iteration | 7.49 | 1.03 | 1.03 | **0.15** |
| `sumDynamic` | iteration | 13.14 | 0.77 | 0.77 | **0.15** |

The probe library alone builds in **107 ms** (197 KB) for CFabric; Bun's probe
artifacts are 139 MB (`--compile`) and 54 MB (`--aot`).

### Program build time (ms, median of 3)

| Program | **CFabric `--exe`** | Bun `--compile` | Bun `--compile --aot` |
| :--- | ---: | ---: | ---: |
| `bigint` | **57.51** | 108.20 | 122.30 |
| `fib` | **55.90** | 116.49 | 117.30 |
| `json` | **59.90** | 142.84 | 151.35 |
| `mandelbrot` | **57.60** | 123.46 | 130.24 |
| `primes` | **59.52** | 113.84 | 134.26 |
| `sort` | **65.09** | 113.89 | 156.70 |
| `strings` | **56.61** | 108.35 | 141.86 |

CFabric's full-executable builds are **56–65 ms** — about 2× faster than Bun's
0.11–0.16 s. (The previous 1.0–1.3 s figure came from `cf_rt_core_symbols_text()`
rescanning the catalog for each runtime symbol; indexing function definitions
once removed that bottleneck.)

### Program binary size (bytes)

| Program | **CFabric `--exe`** | Bun `--compile` | Bun `--compile --aot` |
| :--- | ---: | ---: | ---: |
| `bigint` | **172,152** | 139,496,658 | 53,452,642 |
| `fib` | **172,136** | 139,496,658 | 53,271,010 |
| `json` | **190,232** | 139,496,658 | 53,535,202 |
| `mandelbrot` | **172,176** | 139,496,658 | 53,271,010 |
| `primes` | **172,344** | 139,496,658 | 53,436,130 |
| `sort` | **173,000** | 139,496,658 | 53,667,298 |
| `strings` | **172,568** | 139,496,658 | 53,436,130 |

CFabric executables are **172–190 KB**; Bun embeds its runtime at **53 MB**
(`--aot`) or **139 MB** (`--compile`, ~280–810× larger).

### Program execution time (ms, startup-subtracted)

| Program | **CFabric** | **Bun run** | **Bun `--compile`** | **Bun `--compile --aot`** |
| :--- | ---: | ---: | ---: | ---: |
| `bigint` | 10.13 | 4.30 | 4.55 | **3.36** |
| `fib` | 537.09 | 315.38 | 313.81 | **165.91** |
| `json` | 93.85 | 23.96 | 29.38 | **19.30** |
| `mandelbrot` | 86.94 | 84.67 | 83.90 | **68.53** |
| `primes` | 13.85 | 7.54 | 6.82 | **3.51** |
| `sort` | 31.24 | 13.53 | 12.41 | **6.31** |
| `strings` | 21.70 | 15.60 | 15.91 | **9.96** |

CFabric is closest on floating-point `mandelbrot` (1.27× slower than Bun AOT).
The remaining gap ranking is `sort` 4.95×, `json` 4.86×, `primes` 3.95×,
`fib` 3.24×, `bigint` 3.02×, `strings` 2.18×, and `mandelbrot` 1.27×.
Sampling and profiling drove the latest rounds: a safe-integer fast path in
`cf_ts_format_number()` removed `snprintf`/`__dtoa` from number formatting;
typed-array element propagation added unboxed numeric/bool reads, in-place
numeric array writes, typed `push`, and direct `.length` reads; pooled boxes,
aggregates and short strings plus a stack-backed JSON stringify buffer removed
allocation churn; and inlined reference-count checks cut hot-loop helper calls.
Together these cut `primes` from 762 to 13.9 ms, `sort` from 433 to 31.2 ms,
`json` from 313 to 93.9 ms, `strings` from 240 to 21.7 ms, and `sumDynamic`
from 130 to 13.1 ns/iteration across the optimization passes. Bun run and
`--compile` are nearly identical (the latter is JIT-compiled at runtime);
`--aot` compiles to native code at build time, is experimental, and its
inlining/hoisting makes some probe numbers (especially `textLength` and the
call probes) an optimistic upper bound.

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
