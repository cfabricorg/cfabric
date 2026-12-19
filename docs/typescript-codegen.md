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

For the macOS host timings and disassembly, continue in the same shell.

```sh
./cfabric -shared -o "$out/codegen.dylib" bench/ts/codegen.ts
cc -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc \
    bench/ts/codegen.c "$out/codegen.dylib" -o "$out/bench"
"$out/bench"
objdump -d "$out/codegen.dylib" > "$out/arm64.s"
size -m "$out/rpc"
```
