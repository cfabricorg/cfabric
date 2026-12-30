# Chapel in CFabric

CFabric has an experimental [Chapel frontend](../src/frontend/chapel/).
It tokenizes Chapel, resolves scoped bindings, checks a typed syntax tree
and emits internal C for CFabric's existing compiler pipeline. It needs no
external Chapel compiler. It implements a numerical subset of standard
Chapel. The [roadmap](../src/frontend/chapel/PLAN.md) tracks compatibility.

[Source-level tuning](#cfabric-extension-for-source-level-tuning) with
`@tune` and `--gpu-tune` is an optional CFabric extension. The compiler
only benchmarks the GPU when explicitly requested.

## Run the examples

From the repository root, use the default build or build with only C
and Chapel in a clean checkout.

```sh
make -j8 FRONTENDS='c chapel' LEGACY_MICRO=0 cfabric
./cfabric examples/chapel/sum_sq.chpl
./cfabric examples/chapel/tile_views.chpl
./cfabric --parallel=4 --explain-parallel examples/chapel/relu.chpl
python3 tests/frontends/chapel/test_chapel.py
```

[Tile views](../examples/chapel/tile_views.chpl) doubles the four center
elements of a matrix through a borrowed tile. It then takes a row and
a column, reindexes both to start at zero and computes their dot product.
The result is `254`. See [zero-copy views](#zero-copy-array-views) and
[constrained generics](#constrained-generics) for the supported forms.

The [sum of squares](../examples/chapel/sum_sq.chpl) uses a `for param`
loop that folds to 385. The [ReLU program](../examples/chapel/relu.chpl)
checks 1,048,579 elements by default. Change the length with `-sn=N`.
It borrows both arrays and uses a separate integer reduction to count
mismatches. The expected count is zero.

```chapel
proc relu(const ref x: [?D] ?T, ref y: [D] T) where isRealType(T) {
    forall (input, output) in zip(x, y) do output = max(input, 0.0:T);
}
```

`--lang=chapel`, `--lang=chpl` and the old `--lang=microchapel` alias
select the same frontend. The legacy translator has been removed.

## Supported subset

| Construct | Current limits |
|---|---|
| Scalar expressions | Decimal literals, arithmetic, comparisons, logical operators, casts, matching numeric `min` and `max`. Types include `bool`, signed `int` and `real` at 32 or 64 bits. |
| Declarations | Scoped `var`, `const` and scalar `param`. Module-level `config param` accepts compile-time overrides. |
| Procedures | Define before use. Typed scalar arguments, scalar or void returns and scalar C exports. Use module statements or a zero-argument `proc main()`. |
| Generics | Scalar and array type queries, `param` and `type` formals, compile-time `where` tests and constrained overloads with a common signature structure. |
| Control flow | Blocks, `if`, `while`, `for`, `foreach` and `forall` with braces or single statements. Unit ranges use `..` or `..<`. Compile-time `for param` also accepts `by`. |
| Iteration | Array elements, domain coordinates, host `zip` loops and [range-backed iterators](#range-backed-iterators). |
| Domains | Constant rectangular domains with one or two dimensions. Nonzero origins, empty ranges and tuple iteration are supported. Each extent must fit a signed 32-bit integer. |
| Arrays | Zero-initialized local dense storage, indexed reads and writes, `.size`, scalar fills and same-domain whole-array arithmetic. One queried domain per internal procedure. Use `[?D] ?T` for rank-polymorphic array arguments. Exports can borrow rank-one and rank-two strided input views. |
| Views | Rank-one and rank-two host slices support `ref`, `const ref` and checked `reindex`. Exported descriptors can participate in sliced dot products. |
| Reductions | Sums, products, extrema and Boolean operators. Host code also supports rank-one location reductions and inclusive scans, and scalar reduction intents. |
| GPU | Exported grid loops, CUDA block attributes, [shared memory](#cuda-block-shared-memory) and a single [resident CUDA region](#gpu-local-arrays-across-loops). |
| Output | One scalar per `writeln`. Formatting uses the C runtime and may differ from upstream. |

Promoted arrays must have matching shapes. Internal array arguments share
a declared domain or pass checked views with identical index sets.
The compiler uses a checked offset for general subscripts and can reuse a
known domain coordinate directly. Small nonempty local arrays with
literal bounds can use zero-initialized stack storage within a 1 KiB
budget per procedure. Larger or dynamic arrays use `calloc` and `free`. Invalid extents, bounds errors and allocation failures terminate
the generated process. Avoid these paths inside a long-lived embedded host.

The host implementation lowers supported `forall` bodies to serializable
loops. Use `--parallel=N` to enable CFabric's automatic CPU loop dispatch.
Only eligible loops are outlined. Check actual dispatch in diagnostics.
This is not a general implementation of task intents or a race detector.

General modules, full overload resolution, arbitrary iterators,
`coforall`, synchronization variables, distributed locales and general GPU placement
remain open. Full Chapel compatibility and numerical parity across targets
have not been established.

## Zero-copy array views

On the host, take a `ref` or `const ref` slice of a rank-one or rank-two
array. Each dimension accepts a scalar index, `..`, `lo..hi` or `lo..<hi`.
Scalar selectors drop a dimension. The view preserves index origins and
strides, including when a column is passed to a rank-one array formal.

A generic `ref x: [?D] ?T` or `const ref x: [?D] ?T` accepts a vector,
a matrix or a rectangular tile. Each rank and storage layout gets its
own specialization. Bounds and stride values are passed at runtime.
For example, the following call updates six elements in place.

```chapel
proc bump(ref x: [?D] ?T) where x.rank == 2 && isIntegralType(T) {
    forall (i,j) in D do x[i,j] += 1;
}
var a: [0..<6, 0..<8] int;
bump(a[1..2, 3..5]);
writeln(+ reduce a);  // 6
```

A vector can also be paired with each row of a matrix in a reduction.

```chapel
var w: [0..<3, 0..<4] int;
var x: [0..<4] int;
var y: [0..<3] int;
ref column = w[.., 1];
column = 2;
x = 3;
forall row in 0..<3 do y[row] = + reduce (w[row, ..] * x);
writeln(+ reduce y);  // 18
```

Use [`reindex`](https://chapel-lang.org/docs/language/spec/arrays.html)
to give a borrowed array or slice new logical indices. For example,
`ref samples = w[.., 1].reindex(1..3);` maps `samples[1]` to `w[0,1]`
in the example above. Supply a constant rectangular domain or one
range per dimension. The shape must match on every axis. CFabric
also accepts `ref allRows = w;` for a whole-array alias and supports
`.size`, `.rank` and iteration over `.domain` on unnamed slices.

For exported strided inputs, use one whole vector or one retained
axis in a reduction. [project_views.chpl](../examples/chapel/project_views.chpl)
uses `+ reduce (x * w[row, ..])`. Both operands use the same extent
argument. The compiler lowers this directly to the indexed reduction,
including on GPU targets. The caller supplies element offsets and strides.

Use `ref` for a writable exported view. For example, the following kernel
writes directly into a padded, transposed or reversed destination.

```chapel
export proc copyTile(rows: int(32), cols: int(32),
                     const ref x: [0..<rows, 0..<cols] real(32),
                     ref y: [0..<rows, 0..<cols] real(32)) {
    forall (i, j) in {0..<rows, 0..<cols} do y[i,j] = x[i,j];
}
```

The native and CUDA descriptor ABI for each array is a pointer, a signed
64-bit element offset, then one signed 64-bit element stride per axis.
The pointer for `ref` is writable. Callers must provide valid addresses,
disjoint inputs and outputs, and distinct addresses for parallel writes.
CUDA automatic loops require matching output dimensions and indices,
including `y[t,row]` for batched projections. Writable descriptors are
unavailable with autotuning and the Metal and HIP automatic launch paths.

Selectors are evaluated once. Views borrow the original allocation and
do not own or free it. The reduction reads both inputs directly.
A whole-slice assignment that might overwrite an input snapshots its
right-hand side. Slice bounds and conforming shapes are checked at runtime.

## Zippered and element iteration

Host `for`, `foreach` and `forall` loops can iterate directly over dense
arrays and their views. Use `A.domain` for indices. Use `zip` for up to
16 same-shaped arrays, slices or one-dimensional named domains. Elements
are paired by position even when lower bounds differ. Mutable array
elements are writable aliases. The compiler emits one loop with no tuple
array or intermediate product. For contiguous FP32 and FP64 pairs,
the CPU vectorizer recognizes elementwise addition, subtraction and
multiplication. It guards potential aliasing and handles a scalar tail.
Use `--netlist` to check for `VADD`, `VSUB` or `VMUL` and compare against
`--no-simd`.

```chapel
var a, b, y: [0..<1024] real(32);
forall (u, v, outVal) in zip(a, b, y) do outVal = u * v;
```

## Reduction operators

Use `+ reduce`, `* reduce`, `min reduce` and `max reduce` with numerical
arrays, promoted expressions or zero-based indexed comprehensions. Boolean
operands support `&& reduce` and `|| reduce`. Indexed GPU reductions other
than sums use a scalar accumulator per output. On the host, destructure
`const (peak, i) = maxloc reduce zip(x, x.domain);` for a rank-one array.
`minloc` also returns the first matching logical index, including on a
view with a nonzero origin.

## Inclusive scans

On the host use `prefix = + scan (x*x);` with a rank-one array or slice
destination. The same numerical and Boolean operators as for reductions
are available. A serial pass consumes the expression directly and stores
each inclusive prefix. Exact in-place scans are supported. Potentially
overlapping slices use a snapshot.

## Scalar reduce intents

Use `forall i in 0..<n with (+ reduce total) do total += i;` to accumulate
into an existing scalar. Multiple scalar intents may appear in one
`with` clause. Use `reduce=` with any supported scalar operator or the
matching `+=` and `*=` forms. The host implementation includes the
initial value and uses a serial loop unless CPU dispatch can safely
outline the reduction. Arbitrary assignments to the accumulator and
task-parallel intents are unsupported.

## Promoted initializers

A host declaration such as `const y = sq(x + bias) * scale;` can call a
scalar inline helper on arrays. The result uses the first promoted
operand's domain unless the declaration supplies a conforming shape.
Arithmetic and inlined calls share one pass into the result. A value
declaration such as `var copy = x[1..3];` owns its storage. Use `ref`
when changes should reach the source. Initializers can also infer the
array produced by `var prefix = + scan x;`.

## Range-backed iterators

CFabric inlines a single integer range and one scalar `yield` from
a user-defined iterator. Provide a serial overload for `for` or `foreach`
and a standalone parallel overload for `forall`. An iterator argument
that may change is captured once. This subset does not support arbitrary
suspension, leader/follower pairs or multiple yield sites.

```chapel
iter evens(n: int) { for i in 0..<n do yield 2*i; }
iter evens(n: int, param tag: iterKind) where tag == iterKind.standalone {
    forall i in 0..<n do yield 2*i;
}
var a: [0..<16] int;
forall j in evens(8) do a[j] = j;
```

See the [Chapel parallel iterator primer](https://chapel-lang.org/docs/primers/parIters.html).

## Compile-time settings

Use `param` for scalar compile-time constants and `config param` for values
selected by the build. Declare settings before use, one per declaration.
The compiler evaluates numeric and Boolean literals, earlier parameters,
casts, arithmetic, comparisons and logical operators.

```chapel
config param width = 8;
param elements = width * 4;
proc main() { writeln(elements); }
```

With this code in `size.chpl`, `./cfabric -swidth=16 size.chpl` prints 64.
Place options before the input path. A Boolean flag such as `-sdebug`
sets `config param debug = false;` to true. Quote expressions containing
shell metacharacters. Unknown and duplicate settings are errors.

An `if` statement with a parameter condition is resolved before GPU loop
matching. Only the selected branch contributes code, types and packed
input formats. A conditional expression such as
`const x = if enabled then a[i] else b[i];` requires a parameter condition.
Ordinary runtime `if` statements remain available on the host.

Type aliases resolve before checking arguments and casts. Use a
`config type` for a type that callers can set directly or derive a type
from earlier parameters.

```chapel
config param bits = 32;
config type Element = real(bits);
config param packed = false;
type Weight = if packed then uint(16) else Element;
```

For example, `-s'Element=real(64)'` selects double precision. A width must
be an integer parameter expression. An alias for `uint(16)` retains the
restrictions on read-only packed inputs.

### Shared configurations

A kernel can `use KernelConfig;` or import selected names with
`use KernelConfig only Weight, packed;`. Put the settings above in
`KernelConfig.chpl`, optionally enclosed in `module KernelConfig { ... }`.
The compiler looks beside the input file first, then in each `-M` directory
from left to right. Keep the module outside the kernel directory to select
different defaults by changing the search path.

```sh
./cfabric -M configs/cuda -sKernelConfig.packed=true -c -o kernel.o kernel.chpl
./cfabric -M configs/cpu -c -o kernel.o kernel.chpl
```

Configuration files can use other configuration modules. Each is loaded
once. Imports are private to the importing module. Cycles and conflicting
names are errors. These modules support parameters, types, inline helpers and the two
packed conversion externs. General module initialization is unsupported.
The main file can have one explicit module wrapper.

### Procedure specialization

Use a `param` formal when a helper needs a compile-time value. A `type`
formal accepts a type or alias. Untyped scalar arguments specialize by
type and still receive their values at runtime. A later formal can refer
to an earlier parameter or type.

```chapel
config param useScale = true;
inline proc scale(type T, x: T, param enabled: bool = true): T {
    if enabled then return x + x;
    else return x;
}
proc twice(param n: int) param { return n * 2; }
param width = twice(16);
writeln(scale(int, width, useScale));
```

The example prints 64 by default and 32 with `-suseScale=false`.
Each call resolves in the helper's declaration scope. Within one compilation,
calls with the same parameter values and types after defaults and
conversions reuse a specialization. Only runtime arguments appear in
its generated signature.
A procedure returning `param` takes only compile-time arguments and must
reduce to one constant return expression. Use positional arguments.
Trailing parameter defaults are supported. Keep `main` and exported entry
points concrete, and use inline helpers within GPU expressions.

### Constrained generics

A generic procedure can use a `where` clause over parameters and scalar
type comparisons. Overloads must have the same number and kinds of
formals. A single matching constrained overload takes priority over an
unconstrained fallback. Overlapping matches and missing matches are errors.
The compiler resolves only the selected body.

```chapel
proc scale(x, param factor: int) where factor == 1 do return x;
proc scale(x, param factor: int) where factor != 1 do return x * factor;
proc isSingle(type T) param where T == real(32) do return true;
proc isSingle(type T) param do return false;
```

Use `x.type == int(32)` to test an inferred scalar type. A formal
`x: ?T` binds the type as `T`. For an array, `[?D] ?T` binds its domain
and element type. Passing a slice preserves the underlying element type
and strides. The compiler can fold `x.eltType`, `x.rank` and the
[Types module](https://chapel-lang.org/docs/modules/standard/Types.html)
predicates `isNumericType`, `isIntegralType`, `isIntType`, `isUintType`,
`isRealType` and `isBoolType`. Use `numBits(T)` for numeric widths.

```chapel
proc dot(const ref x: [?D] ?T, const ref w: [D] T)
    where isRealType(T) && numBits(T) == 32 do return + reduce (x*w);
```

This subset does not rank candidates by implicit conversions or implement
interfaces.

### Compile-time loops

A `for param` loop expands before lowering. Each iteration has its own scope
and its index can select a branch or a procedure specialization.

```chapel
config param width = 4;
proc weighted(param n: int, x: int) {
    var total = 0;
    for param i in 0..<n do total += (i+1)*x;
    return total;
}
writeln(weighted(width, 3));
```

Bounds and strides must be integer parameter expressions. A negative stride
starts at the high end, so `0..<8 by -2` visits 7, 5, 3 and 1. Empty ranges
generate no statements. CFabric limits expansion to 4,096 iterations per
loop and 16,384 across the compilation, including nested loops. Use an
ordinary `for` or a reduction for large or runtime-dependent bounds.

### Inline helpers

An `inline proc` can accept scalars and direct `c_ptrConst` inputs. After
parameter folding its body must be a single return expression. It can
call other inline helpers and builtins. Ordinary calls, recursion,
reductions inside the helper and mutable pointer arguments are unsupported.

```chapel
extern proc __builtin_cfabric_bf16(bits: uint(16)): real(32);
inline proc decode(bits: uint(16)): real(32) {
    return __builtin_cfabric_bf16(bits);
}
```

With a read-only packed pointer `w`, use `decode(w[i])` inside the reduction.
The compiler substitutes the typed expression before matching vector loads
and generating the Metal argument descriptors.

## Numerical C interop

`use CTypes;` enables typed `c_ptr(T)` and `c_ptrConst(T)` formals for
scalar element types. The caller owns storage and must validate all
lengths, strides, lifetimes and overlap. Pointer subscripts are unchecked.
`use Math;` enables real-valued `sqrt` and `exp`. These imports recognize
the listed names only. Indexed sums over zero-based half-open ranges lower
directly to reduction loops. The optimizer may combine partial sums in
a different order, so floating-point results can differ from a serial fold.

    use CTypes;
    export proc dot(x: c_ptrConst(real(32)), w: c_ptrConst(real(32)),
                    n: int(32)): real(32) {
        return + reduce [i in 0..<n] x[i] * w[i];
    }

Use `--overflow-checks` for the shared compiler's checked integer operations
and conversions. A violation traps the generated program. This option can
inhibit vectorization. Pointer extents and floating-point exceptions remain
the caller's responsibility.

## Contiguous reductions

The [projection](../examples/chapel/project.chpl) takes row-major weights
and a contiguous feature vector. The common C, Fab and Chapel lowering
recognizes FP32 and FP64 dot products with a loop-invariant signed 64-bit
row offset. By default native SIMD handles the tail in scalar order. ARM64 projection
rows with a variable width and separate inputs use four FP32 accumulators
or eight with packed weights. A sum of squares consumes a single input stream. Use
`CF_SIMD_DEBUG=1`, `--netlist` and a `--no-simd` control to inspect the choice.

For packed weights, C can use `__builtin_cfabric_bf16(w[i])` with an
`unsigned short` input. It preserves the BF16 bits as the high half of an
FP32 word. In `sum += x[i] * __builtin_cfabric_bf16(w[i]);` the ARM64 and
x64 paths can widen eight weights from a single 16-byte load with no FP32
scratch row. Use `__has_builtin(__builtin_cfabric_bf16)` to guard the
extension. The IEEE half counterpart is `__builtin_cfabric_fp16` on ARM64,
x64 v3/v4 objects, HIP, CUDA and Metal. Chapel exposes both through
typed extern declarations.

### Choosing a CPU projection kernel

The following settings are opt-in. Vector reductions can change FP32
rounding. Use `--no-simd` as a scalar control. Target settings describe
the machine that will run the object. They do not probe that machine.

| Build setting | Effect |
|---|---|
| `CF_SIMD_DOT_TAIL=1` | Handle remaining full vectors before the scalar tail. Packed weights require at least eight accessible elements. |
| `CF_SIMD_DOT_ROWS=4` | Share FP32 input loads across four output rows of the dense Chapel projection. Overlap, leftover rows and small extents use the ordinary loop. Disabled with CPU parallel dispatch. |
| `CF_X64_CPU=v3` | Request AVX, FMA, BMI2, ABM and F16C for hosted x64 output. Add `CF_X64_VEC8=1` for eight-wide FP32 vectors. |
| `CF_X64_CPU=v4` | Also use a 16-lane AVX-512 FP32 dot with masked final loads for eligible runtime widths. |
| `CF_ARM64_CPU=sve` or `sve2` | Use a vector-length-independent SVE FP32 dot on a compatible ARM64 destination. Both settings use the same SVE instructions. |

The predicated paths target signed 32-bit runtime bounds with 64-bit
indices. They replace the ordinary single-row loop. The four-row path
uses its own vector loop. Compare variants separately before combining
settings. Never run a specialized object on an incompatible CPU.

```sh
CF_SIMD_DOT_ROWS=4 ./cfabric -c examples/chapel/project.chpl -o /tmp/project.o
cc -O3 -DPROJECT_TAILS bench/chapel_project.c /tmp/project.o -o /tmp/project
/tmp/project
```

The tail probe checks widths 0 through 65. Repeat the compile without
the environment variable for the baseline. These local ARM64 medians
in microseconds came from five alternating runs of the FP32 probe with
256 calls per sample at the short widths and 24 at 1024 columns.

| Rows × columns | Default | Vector tails | Four rows |
|---|---:|---:|---:|
| 1024 × 15 | 4.598 | 3.320 | 1.547 |
| 1024 × 31 | 6.027 | 4.484 | 2.410 |
| 1024 × 32 | 2.633 | 2.641 | 2.164 |
| 1024 × 1024 | 86.083 | 86.125 | 79.708 |

For the backward pass, the native ARM64 and x64 vectorizers can update
one contiguous FP32 or FP64 destination from up to four scaled rows.
Keep the old destination first and bind each scale outside the loop.

```chapel
foreach i in 0..<n {
    y[i] = y[i] + a*x0[i] + b*x1[i] + c*x2[i] + d*x3[i];
}
```

The loop loads and stores each destination vector once. It accumulates
the rows in the written order. Parenthesizing a sum of products before
adding it to `y[i]` changes the rounding order and prevents this match.
The compiler checks each source for forward overlap and uses the scalar
loop when a store could affect a later lane in the same vector iteration.

### Selecting projection variants

The three dense exports share [ProjectionConfig.chpl](../examples/chapel/ProjectionConfig.chpl).
Set `-sinputFormat=FP32` and `-sweightFormat=FP16` independently. Each
accepts `FP32`, `FP16` or `BF16` on supported targets. The selected storage
types change the pointer contract. Each input uses the same `decode`
helper specialized by storage type and format. The format tests disappear
before GPU lowering. Accumulation and output stay FP32.

| Source | Default features | Default weights | Additional settings |
|---|---|---|---|
| `project.chpl` | FP32 | FP32 | `ColumnCount`, `fixedCols`, `unroll` |
| `project_batch.chpl` | FP32 | BF16 | |
| `project_residual.chpl` | FP32 | BF16 | `useBias`, `useResidual`, `activation` |

```sh
./cfabric -sweightFormat=FP16 --gpu=cuda --gpu-auto-loop examples/chapel/project.chpl
./cfabric -sinputFormat=BF16 -sweightFormat=FP32 --gpu=metal --gpu-auto-loop examples/chapel/project_batch.chpl
./cfabric -suseResidual=false -c -o bias.o examples/chapel/project_residual.chpl
./cfabric --gpu=cuda --gpu-auto-loop --gpu-tensor-cores -sactivation=SILU examples/chapel/project_residual.chpl -o silu.ptx
```

The two fused additions default to enabled. Disabling an addition removes
its load and arithmetic. The argument list stays fixed, so callers still
pass the bias and skip buffers. For a plain matrix with two input buffers
use `project_batch.chpl`.

[Activations.chpl](../examples/chapel/Activations.chpl) selects the final
FP32 operation at compile time. With both additions enabled, each output
uses `z = (sum + bias[row]) + skip[t*rows + row]`. The default
`-sactivation=NONE` stores `z`. Use `RELU` for `max(z, 0)` or `SILU`
for `z / (1 + exp(-z))`. The GPU performs the activation before the
single output store. This saves a separate launch and a read and write of
the FP32 output. Native callers using SiLU may need to link with `-lm`.

### Reusing compiled GPU source

Pass `--gpu-cache=DIR` with `--gpu-auto-loop` to cache CUDA PTX, HIP C
or Metal source across CFabric invocations. For example, run this twice
to see a miss followed by a hit on stderr.

```sh
./cfabric --gpu=cuda --gpu-auto-loop --gpu-schedule=auto \
  --gpu-cache="$HOME/.cfabric-chapel" -sweightFormat=BF16 \
  -o /tmp/project.ptx examples/chapel/project.chpl
```

CFabric creates the final directory if its parent exists. Use a directory
you own, with group and other write access disabled. An unavailable cache
falls back to compilation. Entries are checksummed and published by atomic
rename. Remove the directory to reclaim the space.

Each invocation still parses Chapel and resolves imports. A hit skips
lowering, optimization and GPU source emission. The key covers compiler
file identity and timestamps, input and module contents and paths, target,
and ordered compilation options including `-s`, `-M` and the schedule.
Changing only the name passed to `-o` reuses an entry. Safe mode, profile
builds and diagnostic requests such as `--netlist` bypass the cache.
The GPU driver remains responsible for compiling and loading the result.

## Chapel GPU projection

Select a void export with a single `forall i in 0..<n`, optional scalar
locals and one or more `output[i] = expression` stores to distinct or
repeated outputs, optionally inside runtime `if` statements. Each thread
owns one loop index, so the stores stay disjoint and keep source order. A private `var` can accumulate results
across unrolled iterations and resets for each output. Assignments to
captured scalars are rejected. Use a one-dimensional launch, disjoint
device buffers and validated extents. A CUDA elementwise loop may read
its own `output[i]` or another output in the same loop at `i`, including
through a local. Other mutable inputs, shifted indices and in-place warp
reductions are rejected.
The grid-stride loop covers more rows than threads. A CUDA block with a
multiple of 32 threads distributes indexed FP32 sums over a warp for
`int(32)`, `int(64)` and literal upper bounds. The sum can initialize a
local `const` before the output expression. If any reduction requires a
different element type, the whole row stays on one thread.
Every lane participates in the shuffle, including lanes with zero
contributions. Metal uses `simd_sum` for eligible FP32 reductions with a
32-lane SIMD group and grid and threadgroup sizes divisible by 32.
Other sizes and HIP use one thread per output. Cooperative reductions
change the addition order. The CLI rejects `--gpu-run` and
persistent launches for this pointer-based mapping.

Build the [host and device probe](../bench/chapel_project.c) from the root.
The GPU probes require the relevant vendor runtime and compiler. The host
driver for these probes uses the system C compiler.

```sh
make -j8 cfabric lib
./cfabric -c -o /tmp/project.o examples/chapel/project.chpl
./cfabric --link -o /tmp/project bench/chapel_project.c /tmp/project.o
taskset -c 6 /tmp/project

./cfabric --gpu=cuda --gpu-auto-loop --gpu-kernel=project examples/chapel/project.chpl -o /tmp/project.ptx
cc -O2 -DPROJECT_CUDA -Iinclude bench/chapel_project.c -L. -lcfabric -Wl,-rpath,"$PWD" -ldl -o /tmp/project-cuda
/tmp/project-cuda /tmp/project.ptx

./cfabric --gpu=hip --gpu-auto-loop --gpu-kernel=project examples/chapel/project.chpl -o /tmp/project.hip
cc -O2 -DPROJECT_HIP -Iinclude bench/chapel_project.c -L. -lcfabric -Wl,-rpath,"$PWD" -ldl -o /tmp/project-hip
/tmp/project-hip /tmp/project.hip
```

### GPU-local arrays across loops

[resident.chpl](../examples/chapel/resident.chpl) uses a single
[Chapel GPU sublocale](https://chapel-lang.org/docs/technotes/gpu.html).
On Linux with CUDA, run it directly with the CFabric driver.

```sh
./cfabric --gpu=cuda --gpu-auto-loop --gpu-run examples/chapel/resident.chpl
```

The example fuses three pointwise loops into a single launch with 64
threads per block. Each thread keeps its element of `y` locally. Only
`x` needs a device buffer, and the host reads four bytes for
`writeln(x[n-1])`. The example prints `390` and reports the allocation,
launch and readback counts on stderr.
Use `-sdevice=1` to select the second visible GPU.

CFabric accepts one `on here.gpus[device] { ... }` block at module scope
or inside a zero-argument `main`. Declare one constant domain `{0..<n}`
and up to 16 local arrays of 32- or 64-bit signed integers or reals.
The ordinal and bounds must be known at compile time. Up to 64 `forall`
or `foreach` loops over this domain may assign individual elements and
use `@gpu.blockSize`. Each array access in a loop must use its index
directly. Conflicting explicit block sizes start separate launches in
stream order. Values used across launches remain in device buffers.
Reads before assignment see zero. Final `writeln` calls accept individual elements with constant
indices. An empty domain with no reads skips CUDA entirely.

This execution mode owns the launch sizes and argument buffers. It
excludes host captures, inter-device transfers, custom scheduling,
profiles, tuning, file output and safe mode. Use the export interface
for caller-managed buffers.

### CUDA loop attributes

The upstream [GPU module](https://chapel-lang.org/docs/modules/standard/GPU.html)
is unstable. CFabric implements the following subset on the outer
`forall` or `foreach` of a CUDA export.

* `@gpu.blockSize(n)` requires a positive integer parameter through
  1024. The generated PTX includes `.reqntid n, 1, 1`. Launch with that
  exact one-dimensional block size.
* `@gpu.itersPerThread(n)` groups consecutive iterations of a 1D loop.
  This form uses a thread schedule and checks the partial final group.
  The optional cyclic argument is unsupported.

Use a CFabric tuning annotation to search actual launch sizes.

```chapel
@tune(64, 128, 256) config param threads = 128;
// Inside the export, immediately before the loop
@gpu.blockSize(threads)
forall row in 0..<rows do
    y[row] = + reduce [i in 0..<cols] x[i] * w[row*cols+i];
```

With a required block size, the compiler tests only the legal launch
for each variant. Version 7 profiles record these sizes in kernel order.
Offline replay verifies the selected PTX and the block requirement.
CPU builds use ordinary loop semantics.

### CUDA block shared memory

[shared_delta.chpl](../examples/chapel/shared_delta.chpl) uses the upstream
`GPU` module's `createSharedArray(real(32), width)` and `syncThreads()`.
CFabric currently accepts one numeric shared array of up to 16 KiB, one
shared store per active thread, a block barrier and one output store per
active thread. Use a fixed `@gpu.blockSize`. The grid advances by whole
blocks and synchronizes again before reusing scratch. Inactive threads
reach both barriers, including in the partial final block. Only read
elements initialized by active threads and keep all indices in bounds.
Divergent barriers and combining this path with warp reductions or
tuning are unsupported.

### Rectangular GPU loops

[transpose.chpl](../examples/chapel/transpose.chpl) shows a two-dimensional
`forall (i,j) in {0..<rows, 0..<cols}`. The GPU frontend flattens this
domain onto a one-dimensional grid. Supply read-only inputs and a single
row-major output `y[i*cols+j]`. Bounds are nonnegative literals or
`int(32)` arguments. The kernel uses wide element offsets and covers
tails even when the grid has fewer threads than elements. A named local
domain or `foreach` loop also works. This path uses elementwise scheduling.

### CUDA Tensor Core projections

```sh
./cfabric --gpu=cuda --gpu-auto-loop --gpu-tensor-cores examples/chapel/project_batch.chpl -o projection.ptx
```

This opt-in lowering recognizes a nested projection with FP32 inputs
and BF16 or FP16 weights, including the optional bias, residual and activation
in [project_residual.chpl](../examples/chapel/project_residual.chpl).
It requires SM 80 or newer. A warp computes 16 outputs across up to eight
inputs, rounding each input to the weight format before FP32 accumulation.
This changes rounding and reduction order. Keep the default for FP32 input
precision. The weight pointer must be four-byte aligned, K must be a positive
multiple of 16 and the block size a multiple of 32 for the fast path.
Other layouts use the ordinary loop. The grid strides across output tiles,
so a grid of `ceil(rows / 64)` blocks of 128 threads covers every batch.
Partial row and batch tiles mask stores and borrow valid inputs for padding.

For reused weights, `--gpu-tensor-cores=packed` changes the weight
argument's layout. Convert the row-major matrix once before using it.
The other arguments, including the unpadded dimensions, stay unchanged.

```sh
./cfabric --gpu=cuda -Iinclude examples/gpu/pack_mma.c -o pack.ptx
./cfabric --gpu=cuda --gpu-auto-loop --gpu-tensor-cores=packed examples/chapel/project_batch.chpl -o packed.ptx
```

[pack_mma](../examples/gpu/pack_mma.c) takes separate source and
destination pointers followed by `rows` and `cols`. Round each extent up
to a multiple of 16. Allocate the product of those extents in 16-bit words,
and launch one thread per eight padded words, rounding the grid up to
a whole block. The packer copies aligned groups using two 64-bit loads.
Misaligned rows and partial groups use individual words. Each tile stores its left
16 by 8 half in row-major order followed by the right half. This lets
a warp fetch each fragment in a contiguous 128-byte stripe. Padding is
zeroed. The scalar fallback also expects the packed layout. Keep the
original matrix if other kernels still read its row-major representation.

For a fixed draft vocabulary, compile the packer with `-DPACK_CANDIDATES`.
Append a device array of unsigned token IDs and the source row count to
the argument list. Set `rows` to the number of candidates. Packing gathers
only those source rows in ID list order and preserves duplicates. Supply
valid IDs since out-of-range rows are zero-filled and a zero logit can win.
Map the projected column back through the same list. Repack only when the
list or weights change. A reduced draft vocabulary can change acceptance.
Keep the full target head and verify proposed IDs against the original model.

Measure the conversion and the two BF16 layouts separately on CUDA device
zero. Add `--prefill8 ../cfllm/build/prefill8.ptx` to include CFLLM's
eight-input kernel when available.

```sh
python3 bench/chapel_cuda_tiles.py --rows 2048 12288 142742
```

The benchmark uses eight inputs of length 2,048, checks every result
against integral dot products, then reports seven groups of launches in
microseconds per call. Each group includes one synchronization. Allocation,
JIT, warmup and transfers are outside the timed interval. Compare the
saving per projection times the number of reuses with the packing cost.
A candidate list that changes every request may have too few reuses.

### Fused CUDA activations on Thor

The [fusion benchmark](../bench/chapel_cuda_fusion.py) compares a single
projection with a projection followed by an in-place activation. Both
projections include bias and residual, and both use the same Chapel
activation helper. The separate kernels share device buffers and run
in order without a synchronization between them.

```sh
taskset -c 6 python3 bench/chapel_cuda_fusion.py
taskset -c 6 python3 bench/chapel_cuda_fusion.py --packed
```

The [Thor samples](../bench/chapel_cuda_fusion_thor.csv) cover 2,048 and
12,288 rows, eight inputs, BF16 weights in both layouts, and ReLU and SiLU.
Each speedup divides the separate median time by the fused median time.

| Columns | Faster fused cases | Median speedup | Range |
|---:|---:|---:|---:|
| 128 | 8 of 8 | 1.40× | 1.10–1.57× |
| 512 | 8 of 8 | 1.17× | 1.02–1.62× |
| 2,048 | 4 of 8 | 1.03× | 0.88–1.55× |

For example, at 2,048 rows and 2,048 columns, fusing SiLU increased
row-major time from 54.32 to 61.39 µs and reduced packed time from
58.11 to 37.61 µs. Measure the layout and shape used by your application.

Each case alternates launch order over seven samples of 64 projections.
Wall time includes Python driver launches and one synchronization per sample.
Compilation, packing, transfers, allocation, warmup and correctness checks
are outside the timer. The GPU was shared and the benchmark left clock
settings unchanged. Each output is checked against a CPU reference and
must match across both paths.

### Tuning activation fusion and weight layout on CUDA

Use the [CUDA adapter](../examples/chapel/project_cuda.py) to select the
activation strategy and weight layout for one shape on an SM 80 or newer
device. If a matrix will serve 32 projections before it changes, run

```sh
python3 examples/chapel/project_cuda.py --rows 2048 --cols 2048 --batch 8 \
  --weights BF16 --weight-uses 32 --activation SILU -o /tmp/projection.ptx
```

`--activation RELU` or `--activation SILU` enables batched tuning. The
defaults are eight FP32 inputs, row-major BF16 weights and both additions
enabled. Use `--weights FP16`, `--no-bias` and `--no-residual` independently.
Omit `--weight-uses` to keep row-major weights or pass `--packed` to force
packing. The Tensor Core alignment and size rules above still apply,
including the scalar fallback.

`--weight-uses N` counts all projections that share a matrix, including
the first. A batch of eight inputs counts as one projection. Use
`--repeats` to set the number of calls in each timing sample independently
of N. The tuner assumes device-resident buffers and excludes host
transfers, allocation and compilation.

The tuner requires **a lower median cost and at least six wins in seven
paired trials** for each decision.

1. Within each layout, keep the activation fused unless a projection
   followed by a separate activation passes both checks. This also applies
   when you fix the layout. The JSON field `separate_wins` counts wins for
   the extra launch in the selected layout.
2. With `--weight-uses`, compare the selected schedules for the two layouts.
   Packing wins a trial when `N * (row_major - packed) > pack` using that
   trial's projection and packing times. The same inequality must hold
   using the three medians. Ties keep row-major weights.

The JSON `comparison` object reports the two `schedules`, the median cost
of packing once in `pack_us`, and the estimated times per projection in
`estimated_us`. The packed estimate includes `pack_us / N`. Check
`packed_wins` to see how often packing paid off at N uses.
`median_min_packed_uses` gives the first winning count using medians
alone. `min_packed_uses` gives the first count that passes both checks,
or `null` if no reuse count qualifies. Changing only N reuses the same
cached timings.

The JSON result gives the selected `layout`, both activation medians for
that layout in microseconds, the selected `schedule` and an ordered
`launches` list with grid dimensions. With
`-o /tmp/projection.ptx`, use the files listed in the current result.

| Step | File | Argument slots |
|---|---|---|
| `prepare` once per packed weight matrix | `projection.pack.ptx` | `w, packed, rows, cols` |
| First launch | `projection.ptx` | `x, w, bias, skip, y, rows, cols, batch` |
| Second launch for `separate` | `projection.activate.ptx` | `y, batch * rows` |

When packing, pass the prepared buffer as `w` to the projection. Launch
the steps on the same stream with the same output buffer. A fused result
needs only the first launch after weight preparation.

Python callers can reuse the returned plan and prepared weights.

```python
import ctypes as C
from examples.chapel.project_cuda import compile_residual

project = compile_residual(2, 16, 1, activation="RELU", weight_uses=32)
x = (C.c_float * 16)(*([1.0] * 16))
w = project.prepare_weights((C.c_uint16 * 32)(*([0x3f80] * 32)))  # BF16 ones
bias = (C.c_float * 2)(1, -20)
skip = (C.c_float * 2)(2, 1)
assert list(project(x, w, bias, skip)) == [19, 0]
```

Inspect `project.layout` and `project.comparison` to see the choice and its
cost estimates. Supply flat FP32 arrays for `x`, `bias` and `skip`. Pass
`None` for disabled additions. Call `prepare_weights` once per matrix with
raw row-major 16-bit words. It returns the original array for a row-major
plan. Reuse its result only with the same layout. Each Python projection
call transfers the inputs and returns a flat FP32 array in batch-major order.

The tuner rotates the projection order over seven trials. With automatic
layout selection each trial times packing first, then uses that matrix
for both packed paths. The tuner verifies all outputs before saving
measurements under `fusion/` in the CUDA adapter cache. The key covers
the GPU and driver, shape, batch, layout, format, activation, enabled
additions, timing settings and each kernel's PTX digest. A hit skips
timing probes. Use `--retune` to refresh the timings under representative
load. `--profile-out` copies the measurements for later use. The compiler's
offline `--gpu-profile` accepts vector profiles only. Use `-o` to export
the batched kernels.

For either projection type, the Python adapter accepts `--profile-in FILE`
or `profile_in=path` to load a specific timing file. This skips schedule
and layout probes even with an empty timing cache. The adapter still
generates or loads the PTX and checks the GPU, driver, compilation options,
kernel digests and timing settings. Missing, invalid or mismatched profiles
raise an error. Use the same `--repeats` as the original run. An automatic
layout profile can be reused with a different `--weight-uses` value.
Automatic layout profiles now use version 4, so the first lookup in
an older cache measures fresh trials. Explicitly imported version 3
profiles measured packing separately. The adapter charges their median
packing time in every trial.

#### Checking the layout decision

To inspect all five timings or compare choices for several reuse counts, run

```sh
python3 bench/chapel_cuda_fusion.py --compare-layouts --rows 2048 --cols 2048
python3 bench/chapel_cuda_fusion.py --weight-uses 1 4 32 --rows 2048 --cols 2048
```

The [Thor layout measurements](../bench/chapel_cuda_layout_thor.csv) cover
two sets of three runs on a shared device. Each run tested 2,048 rows
with 128, 512 and 2,048 columns, eight inputs, BF16 weights, both
additions and either ReLU or SiLU. At 32 uses, all 12 cases that
selected packing used SiLU.

| Decision | Comparisons | Medians alone | Medians and six wins |
|---|---:|---:|---:|
| Launch the activation separately, per layout | 72 | 16 | 2 |
| Pack the weights, per matrix | 36 | 22 | 12 |

For example, in the first 128-column SiLU run the medians favored
packing from ten uses onward, but only four trials favored it at 32
uses. In the third run the two thresholds were four and eleven uses.
Packing passed both checks in eight of the first 18 cases and four of
the next 18. Retune under the load you expect in production.

To repeat one set, run the following command. Each `_ns0` through
`_ns6` column records a whole batch of 64 calls in nanoseconds.
Matching suffixes identify the same trial. Empty thresholds indicate
no crossover.

```sh
taskset -c 6 python3 bench/chapel_cuda_fusion.py --rows 2048 --cols 128 512 2048 \
    --repeats 64 --runs 3 --weight-uses 32
```

### Reusing CUDA weights and buffers across calls

Both tuned projection types support `with project.resident(...)`. Use a
resident block when the weights stay fixed across several calls. The block
loads the selected kernels and allocates their argument slots, inputs and
outputs once. Each call updates the changing inputs and reads the FP32
result. Pass `out=` to reuse a host output array as well.

```python
import ctypes as C
from examples.chapel.project_cuda import compile_residual

project = compile_residual(2, 16, 1, activation="RELU", packed=True)
w = (C.c_uint16 * 32)(*([0x3f80] * 32))  # Row-major BF16 ones
bias = (C.c_float * 2)(1, -20)
x = (C.c_float * 16)(*([1.0] * 16))
skip = (C.c_float * 2)(2, 1)
out = (C.c_float * 2)()

with project.resident(w, bias) as run:
    run(x, skip, out=out)
    assert list(out) == [19, 0]
    skip[1] = 7
    run.upload(x, skip)
    run.launch()
    run.read(out)
    assert list(out) == [19, 3]
```

By default, `resident` takes row-major weights for either layout. When
packing is selected, setup packs once on the GPU and releases the temporary
row-major copy. Pass `prepared=True` if `w` is already the result of
`project.prepare_weights`. Omit `bias` or `skip` when its addition is disabled.
Changing the original host weights or bias after setup has no effect.
Open a new block to replace them.

Use `run.launch(count=N)` to run the selected sequence N times on the
most recently uploaded inputs without any host copies between launches.
It synchronizes once and leaves the last result on the device. Call
`run.read()` for a new host array or `run.read(out)` to fill an existing
one. Use the block on its original thread. Exiting releases the allocations
and modules and restores the previous CUDA context, including on exceptions.

#### Resident projection timings on Thor

The [benchmark](../bench/chapel_cuda_resident.py) compares repeated calls
with the one-call API. Both modes alternate two inputs and residuals and
read every result back. The benchmark excludes tuning, initial weight
preparation and resident setup. The one-call measurement includes per-call
allocation, module loading and weight transfers. The resident measurement
reuses the host output array as well as device storage.

```sh
taskset -c 6 python3 bench/chapel_cuda_resident.py
taskset -c 6 python3 bench/chapel_cuda_resident.py --packed
```

The [Thor samples](../bench/chapel_cuda_resident_thor.csv) use BF16 weights,
eight FP32 inputs, bias, residual and SiLU. Each process alternated the
order of the two modes across seven samples of 16 synchronous calls.
Speedup divides the one-call median by the resident median for that run.
The table summarizes three runs per layout. Other workloads shared the
GPU, so these ratios vary with load.

| Rows × columns | Layout | Median speedup | Range |
|---|---|---:|---:|
| 2,048 × 2,048 | Row-major | 7.29× | 2.84–9.56× |
| 2,048 × 2,048 | Packed | 9.68× | 2.33–10.20× |
| 12,288 × 2,048 | Row-major | 2.98× | 2.10–6.00× |
| 12,288 × 2,048 | Packed | 8.20× | 7.62–9.99× |

### Chaining CUDA projections

Use `resident_chain` to feed one tuned projection's FP32 output directly
to the next on the GPU. Each `Layer` takes its plan, row-major weights
and optional bias. Pass `prepared=True` for weights already converted with
that plan's `prepare_weights`. Each plan keeps its selected schedule,
including any separate activation kernel.

```python
import ctypes as C
from examples.chapel.project_cuda import Layer, compile_projection, resident_chain

up = compile_projection(3, 2)
down = compile_projection(2, 3)
a = (C.c_float * 6)(1, 0, 0, 1, 1, 1)
b = (C.c_float * 6)(1, 0, 1, 0, 1, 1)
x = (C.c_float * 2)(2, 3)

with resident_chain(Layer(up, a), Layer(down, b)) as run:
    assert list(run(x)) == [7, 8]
    run.upload(x)
    run.launch(count=3)
    assert list(run.read()) == [7, 8]
```

All plans must use the same CUDA device and batch size. Vector plans have
batch size one. Each subsequent plan must accept FP32 features and have
as many columns as the preceding plan has rows. The block uploads fixed
parameters once. It reuses same-size intermediate buffers after their
last use, including any later residual reads. For example, six equal-width
layers without residuals need just two output buffers. Each
`launch(count=N)` repeats the entire chain on the same inputs and
synchronizes once at the end.

For each plan compiled with a residual, choose its source in `Layer`.

* `skip_from="input"` adds the original FP32 chain input.
* `skip_from=0` adds the first layer's output. Any earlier zero-based
  layer index works. The residual must have the receiving layer's output shape.
* Omitting `skip_from` takes an external FP32 array. Supply one per external
  residual in layer order, as in `run(x, skip1, skip2, out=out)`.

#### Replaying a CUDA Graph

Pass `graph=True` to `resident_chain` or either plan's `resident` method
to capture the selected kernels once at setup. This includes any separate
activation kernels. Weight packing and host transfers stay outside the
graph. Using the vector plans and weights above, this example replays
the same graph with two inputs.

```python
with resident_chain(Layer(up, a), Layer(down, b), graph=True) as run:
    assert list(run(x)) == [7, 8]
    run.upload((C.c_float * 2)(1, 0))
    run.launch(count=10)
    assert list(run.read()) == [2, 1]
```

Each repetition submits the entire chain in one graph launch. The ten
replays above use the same uploaded input and synchronize once. Changing
inputs or external residuals does not require recapture. Exiting the
block releases the executable graph. Use a new block for different
weights, plans or shapes.

Direct launches remain the default because graph setup has a cost. To
use replay only when the driver exports the required
[CUDA Graph functions](https://docs.nvidia.com/cuda/cuda-driver-api/group__CUDA__GRAPH.html),
pass `graph=up.gpu.supports_graphs`. Explicit `graph=True` reports missing
functions or capture failures as a `RuntimeError`.

#### Choosing replay by expected reuse

Use `graph=AutoGraph(uses=N)` to compare direct launches with graph replay
for a resident block. A use means one call to `run(...)` or `run.launch(...)`.
The first launch sets the number of passes per use for timing. The example
below requests 32 calls of eight passes each. The same option works on
either plan's `resident` method.

```python
from examples.chapel.project_cuda import AutoGraph

with resident_chain(Layer(up, a), Layer(down, b), graph=AutoGraph(uses=32)) as run:
    run.upload(x)
    for _ in range(32):
        run.launch(count=8)
    assert list(run.read()) == [7, 8]
    if run.comparison is not None:
        cost = run.comparison
        print(run.graph, cost.min_graph_uses, cost.graph_wins, cost.estimated_us)
```

On a cache miss the first launch runs extra probes on the uploaded inputs.
Seven trials alternate the two modes on the same buffers and check results
against direct execution. The tuner times capture, the first replay and
warmed launches. It spreads capture and any extra first-replay time over
the expected calls. For `N` calls, a trial counts as a replay win when

```text
N × direct > capture + max(first, graph) + (N − 1) × graph
```

Here `graph` is the warmed replay time. Each trial uses its own four
measurements, including the cost of capturing a fresh graph. Automatic
replay requires a win using the four medians **and at least six wins
in seven paired trials**. Ties favor direct launches. This rule allows
one outlier and guards against repeated losses on a busy GPU.

The comparison exposes the evidence behind the choice.

| Field | Meaning |
|---|---|
| `graph_wins` | Number of trials where replay saves time at the requested call count |
| `median_min_graph_uses` | First call count where the median costs favor replay |
| `min_graph_uses` | First call count satisfying both checks |
| `estimated_us` | Median cost estimates per call, including synchronization and excluding host transfers and profiling |

For example, if the medians favor replay at four calls but the
sixth win needs five calls, automatic replay starts at five. Two trials
where warm replay ties or loses rule out automatic replay for this profile
at any call count. The threshold is then `None`. The cost estimates still
show the medians so you can see when the paired trials changed the choice.

`run.graph` reports the selected mode inside the block. The choice holds
until the block closes, even if a later call changes `count`. If capture is
unavailable or fails, automatic mode uses direct launches and sets
`run.graph_fallback`.
Replay errors and incorrect results raise an exception.

Measurements are saved under `graphs/` in the first plan's cache. The key
covers the GPU and driver, kernel code and order, launch dimensions,
argument layout, buffer sharing and passes per call. Changing `uses` only
recalculates the choice. Use `AutoGraph(uses=N, retune=True)` to refresh
the timings under representative load.

#### Profiling a chain ahead of time

Export both the individual schedules and the chain timings on the target
GPU. This example uses the vector weights `a`, `b` and input `x` from
the chaining example. The first launch writes the graph profile, including
on a cache hit. Use `retune=True` to collect fresh measurements.

```python
from pathlib import Path
from examples.chapel.project_cuda import AutoGraph, Layer, compile_projection, resident_chain

profiles = Path("projection-profiles")
profiles.mkdir(exist_ok=True)
up = compile_projection(3, 2, profile_out=profiles/"up.json")
down = compile_projection(2, 3, profile_out=profiles/"down.json")
policy = AutoGraph(uses=32, profile_out=profiles/"chain.json")
with resident_chain(Layer(up, a), Layer(down, b), graph=policy) as run:
    assert list(run(x)) == [7, 8]
```

In a fresh process, pass the saved files as inputs. The block chooses
the mode and captures the graph if needed before accepting the first
input. You can change `uses` without benchmarking again.

```python
up = compile_projection(3, 2, profile_in=profiles/"up.json")
down = compile_projection(2, 3, profile_in=profiles/"down.json")
policy = AutoGraph(uses=100, profile_in=profiles/"chain.json")
with resident_chain(Layer(up, a), Layer(down, b), graph=policy) as run:
    print(run.graph, run.comparison.min_graph_uses)
    assert list(run(x)) == [7, 8]
```

The JSON files contain timings and compatibility information. Supply the
weights and inputs separately. Loading still requires the matching CUDA
device, driver, kernels and buffer connections. Each call must use the
recorded pass count. For a profile made with `run.launch(count=8)`, use
`run.upload(x)`, `run.launch(count=8)` and `run.read()` in production.
Missing or mismatched files raise an error without triggering timing
probes. If graph capture fails during import, the block falls back to
direct execution. If profiling fails during export, the error is reported
and any previous graph profile is preserved.

For the two-layer benchmark, `--profiles-out DIR` writes `up.json`,
`down.json` and `chain.json` under `DIR/<hidden width>/` after checking
both inputs. Use separate directories for different shapes, layouts or
pass counts with the same hidden width. The second command loads all
three files per width, checks both inputs again and reports the decision
for two reuse counts. Both commands require the target CUDA device.

```sh
python3 bench/chapel_cuda_resident.py --cols 128 --rows 128 512 --repeats 8 \
    --graph-uses 32 --profiles-out thor-profiles
python3 bench/chapel_cuda_resident.py --cols 128 --rows 128 512 --repeats 8 \
    --graph-uses 1 32 --profiles-in thor-profiles
```

#### Deploying compiled PTX with its timings

Use `save_package` to ship tuned vector or batched projections in one
JSON file. Pass plans in execution order. The package stores the winning
PTX, any separate activation and packing kernels, and the measurements
used to select the plans. It stores each distinct kernel once. Pass
`graph=run.comparison` to include timings for the whole chain.

New vector and batched plans record `"selection": "paired-v1"`. Use the updated
Python loader or rebuild and relink the C library to read them.
Both loaders keep the original median choice for unmarked plans because
older packages contain only the winning kernels. To apply the new rule
to older timings, import the timing profile and export a new package.

On the build machine, use the vector plans, weights and input above.

```python
from examples.chapel.project_cuda import save_package

with resident_chain(Layer(up, a), Layer(down, b), graph=AutoGraph(uses=32)) as run:
    assert list(run(x)) == [7, 8]
    save_package("pair.json", up, down, graph=run.comparison)
```

For deployment, put `pair.json`, `examples/chapel/project_cuda.py` and
`runtime/python/cfabric_cuda.py` together in the application directory.
The loader uses the Python standard library and the CUDA driver. It needs
no CFabric executable, Chapel sources or writable timing cache. Supply
weights, biases and inputs at runtime.

```python
import ctypes as C
from project_cuda import Layer, load_package, resident_chain

package = load_package("pair.json", device=0)
up, down = package.plans
a = (C.c_float * 6)(1, 0, 0, 1, 1, 1)
b = (C.c_float * 6)(1, 0, 1, 0, 1, 1)
x = (C.c_float * 2)(2, 3)
policy = package.graph(uses=100) if package.graph_count is not None else False
with resident_chain(Layer(up, a), Layer(down, b), graph=policy) as run:
    assert list(run(x)) == [7, 8]
```

For a single plan use `save_package("plan.json", plan)` and
`plan, = load_package("plan.json").plans`. Loaded plans support the
same `resident` and weight preparation methods. For graph timings from
a multi-pass launch, call `run.launch(count=package.graph_count)` after
uploading the input. Recreate the same residual connections when binding
the layers. The package contains measurements for graph selection, and
the resident block captures the graph with its own device buffers.

Treat packages as executable code and load them only from a trusted
source. The loader checks the package checksum, the PTX digests and the
recorded GPU and driver identity. The checksum detects corruption but
does not authenticate the publisher. The CUDA driver still loads the PTX
and may compile it for the device during setup.

The command-line tuner exports one projection with `--package-out FILE`.
The two-layer benchmark accepts `--packages-out DIR` and `--packages-in DIR`
with `--graph-uses`. It writes one file per hidden width, such as
`deploy/512.json`. To package existing measurements, add
`--profiles-in thor-profiles` to the export command using the same options
as the profiling run.

```sh
python3 examples/chapel/project_cuda.py --rows 512 --cols 128 --weights BF16 \
    --package-out vector.json
python3 bench/chapel_cuda_resident.py --cols 128 --rows 128 512 --repeats 8 \
    --graph-uses 32 --packages-out deploy
python3 bench/chapel_cuda_resident.py --cols 128 --rows 128 512 --repeats 8 \
    --graph-uses 1 32 --packages-in deploy
```

#### Running a package from C

The [C example](../examples/chapel/run_package.c) runs the same `pair.json`
as the Python example above. Build the static library and link it into a
64-bit Linux application with a C99 compiler. The deployed executable
needs the package and the CUDA driver. It runs without Python, CFabric,
the CUDA SDK or the tuning cache.

```sh
make cuda-package
cc -std=c99 -O2 -Iinclude examples/chapel/run_package.c \
    build/libcf_cuda_package.a -ldl -o build/run_package
build/run_package pair.json
# 7 8
```

The [public header](../include/cf_cuda_package.h) also works from C++.
`cf_cuda_package_load` verifies the checksum, PTX digests and recorded
schedule without opening the driver. Inspect the layer count and each
plan with `cf_cuda_package_count` and `cf_cuda_package_plan`. Plan pointers
remain valid until `cf_cuda_package_free`.

For a vector plan, `fixed_cols` means the compiled dot product has exactly
`cols` terms. `unrolled` identifies the fully expanded form and implies
`fixed_cols`. Rebuild and relink the library for version 5 vector profiles.
The loader checks the choice against the timings, and the package ships
only the selected PTX for each vector.

Pass one `CfCudaBinding` per plan to `cf_cuda_package_bind`. It checks the
target GPU and driver, uploads row-major weights and any FP32 biases, and
packs weights once when the selected layout requires it. Use raw
`uint16_t` bits for FP16 and BF16 data. A successful bind owns its device
buffers and kernels, so the caller can release the package and host weights.

For layers with residuals, set `skip_from` to an earlier zero-based layer
index, `CF_CUDA_SKIP_INPUT` for the chain input, or `CF_CUDA_SKIP_EXTERNAL`
for a new FP32 array on each call. Supply external arrays in layer order.
The connections must match any recorded graph profile.

The `uses` argument estimates how many calls will share the binding.
Zero requests direct launches. When the estimate reaches the threshold
from both checks, the runtime attempts capture, falling back to direct
launches if capture fails. Check `cf_cuda_run_graph` for the actual mode.
Pass the recorded `cf_cuda_package_passes` to `cf_cuda_run`, or any positive
count if the package returns zero. Each pass repeats the entire chain on
the same input. Input lengths are in bytes and the output length is in
FP32 elements. Each call waits for the result. Reuse the run from one
thread at a time and finish with `cf_cuda_run_free`.

#### Calibrating graph replay for C

The native launch loop has different overhead from the Python driver
calls. Add `--native` to the two-layer benchmark to measure both on the
same compiled kernels. This example adds C timings to the packages in
`deploy` from the export example above. Use a separate output directory
to keep the originals.

```sh
make build/chapel_cuda_native
python3 bench/chapel_cuda_resident.py --cols 128 --rows 128 512 --repeats 8 \
    --graph-uses 1 32 --native --packages-in deploy --packages-out native
```

Omit `--packages-in deploy` to tune both runtimes from scratch.
With `--packages-in`, Python uses the saved timings and the C executable
performs a fresh calibration. The benchmark checks two changing inputs
against separate Python calls before exporting each width.

The package stores `native_samples_ns` alongside the Python `samples_ns`
under the same graph key. Python continues to use its original timings.
The C loader uses the native samples when present, including when they
favor direct launches at every use count. For older packages it uses
the Python estimate. Both runtimes apply the same six-win rule to the
raw samples, including those in existing packages. Rebuild the C library
to pick up the new selection policy. Loading and binding require no
calibration probes.

An application can also calibrate a live run with its own inputs and
weights. Bind with zero expected uses to start in direct mode. In the
[C example](../examples/chapel/run_package.c), insert this before
`cf_cuda_run` to select the mode for 100 subsequent calls.

```c
CfCudaGraphTimings timings;
if (cf_cuda_run_calibrate(run, (CfCudaInput){x, sizeof(x)}, NULL, 0,
                          passes ? passes : 1, 100, &timings, error, sizeof(error))) {
    fprintf(stderr, "%s\n", error);
    cf_cuda_run_free(run);
    return 1;
}
```

Supply external residuals exactly as for `cf_cuda_run`. Calibration
checks the first and warmed results against direct execution. It reports
capture or execution errors to the caller. Success fixes the pass count
for this run and leaves the selected mode active. `timings.min_uses` is
the first call count satisfying both checks, or zero if none qualifies.
The live calibration changes only the binding. Use the benchmark export
to reuse the measurements in another process.

#### Two-layer timings on Thor

The [chain benchmark](../bench/chapel_cuda_resident.py) compares two
individually resident calls with a single chain using the same tuned plans.
Both project eight 512-element inputs to a hidden layer and back, with
BF16 weights, bias and SiLU in each layer. The second layer adds the
original input before SiLU. Chaining saves one synchronization, a round trip
for the hidden layer and a second upload of the input for the residual.
Both modes reuse host output arrays and exclude setup. Every timed call's
output is checked against separate calls outside the timed interval.

```sh
taskset -c 6 python3 bench/chapel_cuda_resident.py --chain --cols 512 --rows 2048 8192 --repeats 32
taskset -c 6 python3 bench/chapel_cuda_resident.py --chain --cols 512 --rows 2048 8192 --repeats 32 --packed
```

Each [run](../bench/chapel_cuda_chain_thor.csv) alternated the order of
the two modes across seven samples of 32 calls. Speedup divides the median
time for separate calls by the median time for the chain. The table shows
the median and range of three runs per configuration. GPU load varied
substantially across runs, so compare modes within each run.

| Hidden width | Layout | Median speedup | Range |
|---:|---|---:|---:|
| 2,048 | Row-major | 1.69× | 1.23–3.62× |
| 2,048 | Packed | 2.84× | 2.78–3.02× |
| 8,192 | Row-major | 2.09× | 1.45–4.34× |
| 8,192 | Packed | 3.02× | 2.70–4.10× |

#### Graph replay timings on Thor

The [replay benchmark](../bench/chapel_cuda_resident.py) uses the same
two-layer structure with 128 input features, row-major BF16 weights and
eight inputs per batch. For each shape, the two modes share the tuned
plans. Timing excludes setup, graph capture and warmup.

```sh
taskset -c 6 python3 bench/chapel_cuda_resident.py --graph --cols 128 --rows 128 512 2048 --repeats 64
```

The `call` samples time 64 calls with alternating inputs, synchronizing and
reading each result. The `launch` samples time `run.launch(count=64)` on
one uploaded input with one final synchronization. Both report microseconds
per pass. The benchmark checks each downloaded result against separate
calls outside the timed interval.

Each of the [five runs](../bench/chapel_cuda_graph_thor.csv) alternated
the order of direct and graph execution across seven samples. The table
shows the median and range of the ratios of direct to graph median time.
Values above 1× favor graph replay.

| Hidden width | Complete call | Range | Resident launch | Range |
|---:|---:|---:|---:|---:|
| 128 | 1.06× | 0.96–1.38× | 1.06× | 1.05–1.17× |
| 512 | 1.05× | 0.87–1.12× | 1.17× | 1.09–1.20× |
| 2,048 | 1.00× | 0.71–1.07× | 1.08× | 1.02–1.13× |

Replay reduced time for repeated resident launches in all 15 comparisons.
Complete calls were slower with replay in four comparisons. GPU load varied
across runs. Measure your own transfer pattern and include capture cost
for short-lived chains.

#### Estimating the replay break-even point

Use `--graph-uses` with expected call counts to see which mode
`AutoGraph` selects. In this mode `--repeats` sets the number of passes
per call. The benchmark measures each chain once per process, reuses
the timings across call counts and checks both inputs in every selected
mode. The CSV estimates are per call. Compare `graph_wins` and
`median_min_graph_uses` with `min_graph_uses` to see the effect of noisy
trials. A blank threshold means no call count qualifies.

```sh
for count in 1 8 64; do
    taskset -c 6 python3 bench/chapel_cuda_resident.py --graph-uses 1 4 32 256 \
        --cols 128 --rows 128 512 2048 --repeats "$count"
done
```

The table gives the original median-only thresholds from the
[Thor estimates](../bench/chapel_cuda_graph_uses_thor.csv).
Each cell uses one set of seven trials. The thresholds depend on load
and the selected kernels. They exclude the cost of collecting a profile.

| Hidden width | 1 pass per call | 8 passes per call | 64 passes per call |
|---:|---:|---:|---:|
| 128 | 17 | 6 | 1 |
| 512 | 16 | 2 | 1 |
| 2,048 | 12 | 2 | 1 |

#### Native and Python graph choices on Thor

The [paired measurements](../bench/chapel_cuda_native_thor.csv) cover
six runs of each pass count with three hidden widths. Each pair uses
identical row-major BF16 kernels, eight inputs, SiLU and an input
residual. Repeat this loop six times to collect the same set of cases.

```sh
make build/chapel_cuda_native
for count in 1 8 64; do
    taskset -c 6 python3 bench/chapel_cuda_resident.py --native --graph-uses 32 \
        --cols 128 --rows 128 512 2048 --repeats "$count" --packages-out "native-$count"
done
```

The checked-in CSV records the original median-only choices, the run
number and seven raw nanosecond samples for each measurement from the
exported packages. Use a fresh output directory for each run to retain
the samples.

Each runtime alternates the order of direct launches and graph replay
over seven trials. Each timed group includes one synchronization after
all passes. The timings exclude host transfers, verification and the
cost of collecting the profile. `warm_graph_us` gives the median warmed
replay time per group. `estimated_graph_us` also spreads capture and any
extra first-replay time across the expected calls.

| Passes per call | Pairs | Different thresholds | Different choices at 32 calls |
|---:|---:|---:|---:|
| 1 | 18 | 11 | 7 |
| 8 | 18 | 16 | 7 |
| 64 | 18 | 7 | 5 |

Using C timings changed the choice in 19 of 54 pairs. Eleven switched
to direct launches and eight to replay. The median capture time across
the 54 profiles was 44.6 µs for C and 65.5 µs for Python. The two
runtimes ran sequentially on a busy shared GPU, and direct execution
times varied substantially. These results do not establish a consistent
end-to-end speedup. Calibrate under representative load.

Applying the six-win rule to the same raw timings at 32 calls changed
47 of the 108 choices to direct launches. Each runtime contributes one
profile per pair. These counts show how often the policy would select
replay on the recorded data. They do not measure future execution time.

| Passes per call | Profiles | Replay with medians alone | Replay with both checks |
|---:|---:|---:|---:|
| 1 | 36 | 19 | 1 |
| 8 | 36 | 27 | 12 |
| 64 | 36 | 27 | 13 |

### Metal projection scheduling

An order-independent `foreach` over a range or domain uses the same
numerical subset and capture restrictions as `forall`. For GPU exports,
both forms require independent output elements and read-only inputs.
Host lowering uses the ordinary loop and reduction optimizers.

For dense FP32 inputs and FP32, BF16 or FP16 weights, a SIMD group can
compute four adjacent rows with a single load of each four-element input
vector. The compiler recognizes `base = row * cols` and a reduction over
`x[i] * w[base + i]`, including packed conversions on either operand.
This also lets four activations share a single BF16 weight vector. Aligned
buffers use native four-element loads (8-byte alignment for packed weights,
16 bytes for FP32). For aligned BF16 weights in single and batched projections, Metal
reads four weights as two 32-bit words. Shifting the low halves and
masking the high halves produces four FP32 values in column order
0, 2, 1, 3. The generated `.xzyw` swizzle restores 0, 1, 2, 3 before
the dot product. This preserves the FP32 reduction order and requires
no native BF16 arithmetic. Unaligned slices retain the packed grid loop.
ARM64 can reinterpret BF16 tails directly in registers. The generated
`// cf_row_tile` annotation lets the MLX adapter reduce the launch size
when both dimensions are multiples of four. Other shapes use the grid
loop with one row per SIMD group or one row per thread. Strided views
keep their original indexing. As with other parallel reductions, floating
point rounding can differ from a serial dot product.

### Batched projections

[project_batch.chpl](../examples/chapel/project_batch.chpl) uses nested
independent loops for a dense `[batch, cols]` input and `[rows, cols]`
weights. Each inner product writes `y[t*rows + row]`. Use zero-based
half-open loops, int(32) dimensions, read-only dense inputs and a disjoint
FP32 output span. The compiler checks the row, column and output strides
by symbol identity. Raw-pointer callers provide the extents and storage.

On Metal the default vector path processes four rows at a time when
rows and columns are multiples of four and vector loads are aligned.
It splits any batch into blocks of four inputs and specializes the last
block for the live input count. Each weight vector feeds all live inputs.
For narrow projections the MLX adapter fills up to 1,024 SIMD groups
with independent input blocks. A grid with a whole multiple of the
four-row groups divides the batch across those groups. When the weight
matrix contains whole strips of 16 rows, neighboring threadgroups work
on successive input blocks for the same strip. This keeps the weights
local without copying them or changing the FP32 reduction order. Other
row counts retain the original layout. Smaller or irregular grids still
cover all outputs by stepping through the rows.
Other shapes and unaligned pointers use the grid loop. The MLX adapter
infers both input shapes and returns `[batch, rows]`. The matrix grid
header requires a matching adapter so older adapters cannot allocate a
single row of results. CUDA uses the general outer grid loop.

With `--gpu-auto-loop`, consecutive parallel loops that update the same
dense FP32 elements can run as one grid. In
[project_stages.chpl](../examples/chapel/project_stages.chpl) each token
uses a precomputed inverse RMS. The compiler keeps the projection, scale,
activation and residual in local scalars through the last store. To try it,
run `./cfabric --gpu=cuda --gpu-auto-loop --gpu-tensor-cores=packed -sactivation=SILU examples/chapel/project_stages.chpl -o stages.ptx`.

Use matching zero-based axes and launch attributes, distinct buffers for
inputs and output, and a single assignment per following loop. Every read
of the previous result must use the current output index. A reduction
across output elements, such as computing a new RMS, needs a separate
grid. Native execution retains the original loop boundaries.

[project_residual.chpl](../examples/chapel/project_residual.chpl) names the
FP32 reduction with `const sum`. Each subsequent immutable FP32 local can
add a read-only bias or residual to the preceding value. An inline scalar
activation can reuse the final local. The Metal vector grid evaluates these
operations in source order on the lane that stores each output.
The bias and residual are optional read-only FP32 arrays. Pass their
axes to MLX with `shapes={"bias": ("rows",), "skip": ("batch", "rows")}`.
Set `config={"activation": "SILU"}` to enable SiLU in MLX. The scalar
grid evaluates the additions and activation even when the dot length is zero.
The fused form uses the vector or scalar grid exclusively.

On Apple GPUs with SIMD-group matrix support, opt in for a direct
reduction store at kernel creation.

```python
from cfabric_mlx import compile_kernel

project = compile_kernel("examples/chapel/project_batch.chpl", "project_batch",
                         config={"inputFormat": "FP32", "weightFormat": "BF16"},
                         simdgroup_matrix=True)
```

The MLX adapter passes each `config` entry to `-s` and accepts a sequence
of search paths in `module_dirs`. Python booleans map to Chapel booleans.
Set `cache_dir` to a directory path to reuse the generated Metal source
across Python processes.

Standalone Metal callers can define `CFABRIC_SIMDGROUP_MATRIX` before
compiling the generated source. The argument slots are unchanged. Use
32-lane SIMD groups, 16-byte aligned buffers and positive row and column
counts divisible by eight. The generated code requires Metal language
version 2.3 or later for FP32 and FP16, and 3.1 or later for BF16.
Check device support before enabling this option. The compiler accumulates
in FP32 for all nine input and weight type pairs. Rounding can differ
because matrix instructions change the reduction order.

### Benchmarking on Metal

[bench/chapel_metal.py](../bench/chapel_metal.py) (`make bench-chapel-metal`)
compiles the projection examples to MSL, launches the kernels through the
in-process Metal runtime and verifies each result against integer reference
math. It needs neither MLX nor the `xcrun metal` toolchain: the MSL is compiled
by the Metal framework, and `bench/chapel_metal.c` learns the device address of
the globals arena with a one-line probe kernel before passing pointer
arguments. Timed launches reuse the resident argument and globals buffers, and
the reported GPU time comes from `MTLCommandBuffer.GPUStartTime..GPUEndTime`,
separate from wall-clock launch latency. The table covers scalar and 32-lane
SIMD launch groups, FP32 and packed BF16 weights, and the vector and
`CFABRIC_SIMDGROUP_MATRIX` batched paths.

The harness can also time a single kernel directly:

```sh
./cfabric --gpu=metal --gpu-auto-loop --gpu-kernel=project examples/chapel/project.chpl -o project.metal
DYLD_LIBRARY_PATH=. ./build/chapel_metal project.metal rows=4096 cols=4096 --group=32
```

`// cf_grid <extent> <lanes>` is the launch contract for cooperative kernels:
the grid is `extent × lanes` threads, one 32-thread SIMD group per extent
element. `// cf_row_tile N cols` divides the group count by `N` when both
extents are multiples of four, and `// cf_matrix` batched kernels multiply the
groups by `min((batch + 3) / 4, 1024 / groups)` for narrow projections. The
harness and the MLX adapter follow this geometry; launching only `extent`
threads silently takes the uncoalesced scalar fallback. Use `--group=1` to
force that scalar path for comparison.

Each group computes a 16×16 tile when both batch and rows are multiples
of 16. Otherwise it computes 8×16 for rows divisible by 16, or 8×8.
Leftover inputs use the vector path. Shapes that fail the matrix checks
retain the default implementation. Measure both paths at production
sizes, especially for small batches or tails.

For example, one M1 Max run with FP32 inputs and BF16 weights of shape
`[4096, 2880]` measured the following median microseconds per projection
across six rounds of 12 MLX calls, rotating the order each round.

| Batch | Before tiling beyond four | Default vector | Matrix enabled |
| ---: | ---: | ---: | ---: |
| 4 | 229 | 229 | 249 |
| 8 | 2277 | 308 | 312 |
| 15 | 3893 | 527 | 541 |
| 16 | 4630 | 583 | 426 |
| 32 | 8257 | 1013 | 724 |
| 64 | 18726 | 2346 | 1477 |

These timings cover a single projection. End-to-end inference also
depends on the batch widths the model runner actually submits.

### MLX bindings and strided inputs

On Apple silicon with MLX installed, run the [examples](../examples/chapel/project_mlx.py)
and [benchmark](../bench/chapel_mlx.py) from the repository root.

```sh
python3 examples/chapel/project_mlx.py
python3 bench/chapel_mlx.py
```

The [binding generator](../runtime/python/cfabric_mlx.py) reads the selected
export's ABI from the generated Metal header. It creates an MLX custom
kernel, derives integer dimensions from input shapes, checks repeated
dimensions and dtypes, and allocates one vector for the output. Compile
once and reuse the callable. With `PYTHONPATH=runtime/python` the
[view example](../examples/chapel/project_views.chpl) needs no manual ABI mapping.

```python
import mlx.core as mx
from cfabric_mlx import compile_kernel

project = compile_kernel("examples/chapel/project_views.chpl", "project")
x = mx.arange(128, dtype=mx.float32)[1::2]
w = mx.ones((64, 32), dtype=mx.float32).T
y = project(x, w)
mx.eval(y)
```

An exported `const ref w: [0..<rows, 0..<cols] real(32)` borrows storage.
Declare its `int(32)` extents before the view. Rank one and two are
supported. The native and device ABI expands each view in place to a
read-only pointer, signed 64-bit element offset, then one signed 64-bit
element stride per axis. The logical address is
`base[offset + row * stride0 + col * stride1]`. MLX provides a pointer
already adjusted for slicing and supplies the actual strides. Views skip
the contiguous copy. Native projection uses SIMD when both inner strides
are one, including padded rows. Other strides use the general loop.

These are unchecked borrowed inputs. Native callers must supply valid
extents, accessible storage, disjoint outputs and representable offsets.
The binding checks shapes but cannot prove arbitrary index expressions
are in bounds. The kernel contract requires one output pointer and a
grid bound supplied by an input dimension. Use either views or dense
pointers for all inputs. For raw pointers supply a shape mapping such as
`shapes={"x": ("cols",), "w": ("rows", "cols")}`. MLX can materialize
noncontiguous inputs in this mode. Binary64 and checked arithmetic use
the general compiler path without generated bindings.

The [single projection](../examples/chapel/project.chpl) with
`-sweightFormat=FP16` or `-sweightFormat=BF16` uses packed input weights, FP32 features, FP32 accumulation and FP32 output. Each conversion
takes one indexed read-only `uint(16)` element. The binding selects
`mx.float16` or `mx.bfloat16` from the declared conversion. General
half arithmetic and packed stores remain open.

### M1 Max projection measurements

Warm 1024 × 1024 projection times in microseconds on an Apple M1 Max.
Each column compares schedules within its own runtime.

| Weight | ARM64 --no-simd | ARM64 SIMD | MLX thread per row | MLX SIMD group per row |
|---|---:|---:|---:|---:|
| FP32 | 1196.08 | 85.88 | 92.24 | 22.36 |
| FP16 | 1230.63 | 55.92 | 89.90 | 21.62 |
| BF16 | 967.00 | 56.54 | 88.53 | 22.86 |

The native probe takes the median of seven batches of 24 calls on one
thread. For FP16 use the following commands. Repeat with `--no-simd` on
the first command for the scalar control. For BF16 replace both occurrences
of `FP16` with `BF16`. For FP32 omit the setting and the C define.

```sh
./cfabric -sweightFormat=FP16 -c -o /tmp/project.o examples/chapel/project.chpl
cc -O3 -DPROJECT_FP16 bench/chapel_project.c /tmp/project.o -o /tmp/project
/tmp/project
```

The MLX 0.33.0 probe takes the median of seven batches of 32 calls with
resident inputs. It includes Python dispatch and one synchronization per
batch. Compilation and reference checks are outside the timer. The
`cooperative=False` control forces one thread per row. Small grids can
be dominated by launch costs. At 64 × 64 the FP32 control took 11.89 µs
and the SIMD group took 14.38 µs. The MLX tests also cover empty inputs,
odd sizes, fused sums and sliced transposes. HIP device execution remains
unverified here.

### Thor projection timings

| Rows × columns | CPU before, µs | CPU SIMD, µs | CUDA thread per row, µs | CUDA warp per row, µs |
|---|---:|---:|---:|---:|
| 64 × 64 | 2.490 | 0.683 | 8.268 | 4.163 |
| 257 × 513 | 106.972 | 22.305 | 35.196 | 6.422 |
| 1024 × 1024 | 782.159 | 156.100 | 81.145 | 15.072 |

[Raw process medians](../bench/chapel_project_thor.csv) come from nine
alternating process pairs after a warmup pair on Linux, CPU 6, variable
clocks. Each process took seven samples of 256, 64 or 24 calls respectively.
The CPU comparison brackets the shared row matcher. CUDA compares the
initial grid mapping with the warp schedule, using 64 threads per block
and enough blocks to cover all rows. Inputs and arguments stay resident.
CUDA timings include launch and one synchronization per sample. Allocation,
compilation, transfers, validation and cold starts are outside the timer.
The HIP probe synchronizes per launch. Use these as warm projection
measurements only.

### CUDA reduction bounds on Thor

The same projection with an `int(64)` column count or a literal reduction
bound used one thread per row before 12f6b4ef. These are medians across
[nine alternating process pairs](../bench/chapel_cuda_bounds_thor.csv)
using the CUDA timing method above. The ordinary `int(32)` projection
already used warps and is outside this comparison.

| Bound | Rows × columns | Before, µs | Warp, µs | Speedup |
|---|---|---:|---:|---:|
| int(64) | 64 × 64 | 8.370 | 4.168 | 2.01× |
| int(64) | 257 × 513 | 33.727 | 8.359 | 4.03× |
| int(64) | 1024 × 1024 | 74.014 | 19.145 | 3.87× |
| literal | 1024 × 2048 | 121.602 | 26.669 | 4.56× |

Use the CUDA probe built above for variable bounds. For a literal, build
the probe with the matching width so validation covers the exact row stride.
A positive `fixedCols` sets the reduction length at compile time. The caller
must pass the matching `cols` and provide full rows of that width.
For short rows, add `-sunroll` to expand the entire dot product with
`for param`. Each GPU thread then computes one output at a time in column
order. This changes rounding compared with a warp reduction. Code size
grows with the width. Without a positive `fixedCols`, `-sunroll` leaves
the dynamic reduction in place.

```sh
./cfabric --gpu=cuda --gpu-auto-loop '-sColumnCount=int(64)' -o /tmp/wide.ptx examples/chapel/project.chpl
./cfabric --gpu=cuda --gpu-auto-loop -sfixedCols=2048 -o /tmp/fixed.ptx examples/chapel/project.chpl
./cfabric --gpu=cuda --gpu-auto-loop -sfixedCols=8 -sunroll -o /tmp/short.ptx examples/chapel/project.chpl
cc -O2 -DPROJECT_CUDA -DPROJECT_FIXED_COLS=2048 -Iinclude bench/chapel_project.c -L. -lcfabric -Wl,-rpath,"$PWD" -ldl -o /tmp/project-fixed
/tmp/project-cuda /tmp/wide.ptx
/tmp/project-fixed /tmp/fixed.ptx
```

### Tuning a vector projection on a CUDA device

**Tuning is off by default.** Ordinary CUDA compilation and
[`--gpu-profile` replay](#rebuilding-a-tuned-kernel-offline) work without
a GPU. On a Linux host with a CUDA driver, add `--gpu-tune` to benchmark
the current GPU in the compiler. This path uses C and loads the driver
at runtime. It needs neither Python nor the CUDA SDK.

```sh
./cfabric --gpu=cuda --gpu-auto-loop --gpu-tune \
  --gpu-rows=16384 --gpu-cols=33 -sweightFormat=BF16 \
  --gpu-profile-out=projection.json -o measured.ptx examples/chapel/project.chpl
```

CFabric compiles the [candidate kernels](#automatic-width-specialization),
checks their results, and emits the winner to `-o` or stdout. Read the
launch geometry from `blocks` and `threads` on stderr. The report also
gives the selected kernel, median microseconds per launch, device and
cache status. **Launch with the measured shape and storage formats.**
A fixed or unrolled kernel reads exactly that many columns.

Use this option only with trusted source. It executes each candidate on
the selected device and is disabled by `--safe`. The default workload is
a dense matrix-vector product with the five arguments in
[`project.chpl`](../examples/chapel/project.chpl). Rows and columns
must be positive and their product must fit in `int(32)`. The compiler
checks the export's argument types and compares every output row against
a CPU reference after each timed batch. Compilation, transfer and
verification stay outside the timer. A failed candidate stops the
search before the winning PTX or measurements are published.

| Compiler option | Effect |
|---|---|
| `--gpu-device=N` | Select a visible CUDA device by ordinal. Defaults to 0. |
| `--gpu-repeats=N` | Time N launches per trial. Defaults to 64. |
| `-sinputFormat=FP16`, `-sweightFormat=BF16` | Choose feature and weight storage independently from FP32, FP16 and BF16. Both default to FP32. |
| `--gpu-cache=DIR` | Store compiled PTX and native `tune-*.json` measurements in this directory. |
| `--gpu-retune` | Rerun the measurements even on a cache hit. |
| `--gpu-profile-out=FILE` | Export a replayable profile on a fresh run or a cache hit. |

The default native cache is `$XDG_CACHE_HOME/cfabric/chapel/native` or
`~/.cache/cfabric/chapel/native`. A hit checks device identity, driver,
shape, formats, timing settings and every candidate's PTX digest. It
skips all kernel launches. A damaged timing entry triggers a new search.
Rerun with `--gpu-retune` under representative load if clocks or competing
workloads change. Export a profile to pin the choice for future builds.

#### Tuning a batched projection

Add `--gpu-batch=N` for the six-argument
[`project_batch.chpl`](../examples/chapel/project_batch.chpl) kernel.
The output contains N vectors of `rows` elements. The compiler tests
64, 128 and 256 threads per block unless `@gpu.blockSize` specifies the
legal size for each candidate. The batched path uses thread scheduling.
It supports `@tune` and explicit parameter lists. Automatic fixed-width
and warp variants are specific to single-vector projections.

```sh
./cfabric --gpu=cuda --gpu-auto-loop --gpu-tune \
  --gpu-rows=131 --gpu-cols=17 --gpu-batch=9 \
  --gpu-profile-out=batch.json -o batch.ptx examples/chapel/project_batch.chpl
./cfabric --gpu=cuda --gpu-auto-loop --gpu-profile=batch.json \
  -o replay.ptx examples/chapel/project_batch.chpl
```

The example defaults to FP32 features and BF16 weights, following
`ProjectionConfig`. Set `-sinputFormat` and `-sweightFormat` to change
storage. Each pairwise product of rows, columns and batch size must
fit in `int(32)`. The driver checks every output against the corresponding
CPU dot product. Version 8 profiles include the batch size and block
size policy. Bias, residual and activation variants are outside this search.

#### Tuning a packed BF16 projection

For a six-argument projection with FP32 activations and BF16 weights,
add `--gpu-tensor-cores=packed` and supply a column count divisible by
16. This requires CUDA compute capability 8.0 or later. Each warp
produces a 16 × 8 tile with FP32 accumulation. The compiler tests
paired and scalar activation loads at 64, 128 and 256 threads per block.
Explicit tuning axes replace this search and keep paired loads.
Required block sizes must be multiples of 32.

```sh
./cfabric --gpu=cuda --gpu-auto-loop --gpu-tune --gpu-tensor-cores=packed \
  --gpu-inline-args --gpu-rows=8192 --gpu-cols=256 --gpu-batch=4 \
  --gpu-profile-out=tiles.json -o tiles.ptx examples/chapel/project_batch.chpl
./cfabric --gpu=cuda --gpu-auto-loop --gpu-profile=tiles.json \
  -o replay.ptx examples/chapel/project_batch.chpl
```

The tuner packs the reference weights before timing and checks each
output against a logical CPU dot product. Pad production weights to
16 rows and pack each 16 × 16 tile as two consecutive 16 × 8 planes.
A version 9 profile restores the packed schedule, load width, and
argument convention. With `--gpu-inline-args`, pass the six 64-bit slots
by value. Otherwise pass their device address. Omit both flags during
replay and repeat any source-specific `-s` options. Use the reported
block count, which accounts for one warp per 16 rows.

#### Searching Chapel parameters

Use `--gpu-tune-param=NAME=v1,v2` to supply your own search space in
place of automatic width specialization. For example, compare a fixed
reduction with its unrolled form in one source file.

```sh
./cfabric --gpu=cuda --gpu-auto-loop --gpu-tune \
  --gpu-rows=4096 --gpu-cols=8 --gpu-tune-param=fixedCols=8 \
  --gpu-tune-param=unroll=false,true --gpu-profile-out=choices.json \
  -o dot.ptx examples/chapel/project.chpl
```

Each list names a Chapel `config param`. Each `NAME=value` pair can
use up to 63 bytes. The last list varies fastest. The compiler tries
up to six lists and 16 combinations at 64, 128 and 256 threads per
block. It compares each combination's
best block size against the first combination using the same paired
win and median rules as the automatic search. Put the baseline first.
Explicit searches use one thread per row by default. Pass
`--gpu-schedule=warp` if every variant supports warp reduction.

This also works for other exports implementing the same vector product
and buffer layout. Keep storage formats fixed and choose values that
preserve the computation and stay within the allocated buffers.
Version 6 profiles record the parameter combinations and replay the
winner with `--gpu-profile`. Repeat any additional source-specific
`-s` settings and module paths on replay. The standard automatic search
writes version 5 profiles that also work with the Python adapter.

#### CFabric extension for source-level tuning

`@tune` is a **CFabric-specific extension** to Chapel. It attaches choices
to a module-level `config param`. Run
[`tuned_rows.chpl`](../examples/chapel/tuned_rows.chpl) to try three
CUDA block sizes and three choices for rows per thread. The two
parameters feed `@gpu.blockSize` and `@gpu.itersPerThread` directly.

```sh
./cfabric --gpu=cuda --gpu-auto-loop --gpu-tune \
  --gpu-rows=4096 --gpu-cols=17 --gpu-profile-out=rows.json \
  -o rows.ptx examples/chapel/tuned_rows.chpl
./cfabric --gpu=cuda --gpu-auto-loop --gpu-profile=rows.json \
  -o replay.ptx examples/chapel/tuned_rows.chpl
```

The first command measures the nine combinations or reads a matching
cache entry. The second rebuilds the selected PTX offline. Omitting
both options compiles the declared defaults of 128 threads and one row
per thread. Use a thread schedule for `@gpu.itersPerThread`.

You can also compare algorithm variants. In a copy of
[`project.chpl`](../examples/chapel/project.chpl), replace the two
settings for a projection with eight columns.

```chapel
config param fixedCols: int = 8;
@tune(false, true)
config param unroll = false;
```

Compile that file with `--gpu=cuda --gpu-auto-loop --gpu-tune
--gpu-rows=4096 --gpu-cols=8`. CFabric benchmarks both choices at each
of the three block sizes and prints the winning `-s` settings. Ordinary
builds validate the attribute, use the declared default or an explicit
`-s` value, and perform no tuning. The attribute describes a Chapel
parameter only. A setting named `blockSize` does not set the CUDA launch
geometry.

Each list contains distinct compile-time scalar expressions compatible
with its declaration. The first choice is the baseline. Multiple lists
use the same limits and schedule rules as `--gpu-tune-param`. Giving
any explicit `--gpu-tune-param` flags replaces the complete source search.
Avoid `-s` overrides of searched parameters during tuning. Without either
form of metadata the compiler uses automatic width specialization.
`--gpu-profile` replays the chosen settings without running a search.

The upstream Chapel compiler reserves top-level attribute names. Use
`@cfabric.tune(false, true)` for the equivalent
[tool-qualified spelling](https://chapel-lang.org/docs/technotes/attributes.html)
in shared sources. Upstream `chpl` can suppress its unknown tool warning
with `--using-attribute-toolname=cfabric`. Only CFabric interprets the
choices as tuning instructions.

#### Tuning from Python

The [CUDA adapter](../examples/chapel/project_cuda.py) exposes the same
automatic vector search to Python callers.

```sh
python3 examples/chapel/project_cuda.py --device 0 --rows 16384 --cols 8 \
  --weights BF16 --cache-dir "$HOME/.cfabric-chapel" -o /tmp/project.ptx
```

The command writes the winning PTX and prints JSON with the specialization,
schedule, grid, median times in microseconds and cache status. Launch
the PTX with those grid dimensions and the usual `x, w, y, rows, cols`
argument slots. **Always pass the measured column count** when `fixed_cols`
is set. The kernel uses it as the row stride and reads a compile-time
number of elements per row. Both `--features` and `--weights` accept
`FP32` (default), `BF16` and `FP16`.
Rows and columns must be positive and fit in `int(32)`.

The Python API also accepts flat ctypes arrays. Pack BF16 and FP16
inputs as raw `c_uint16` bits. The callable copies the arrays to the
device and returns a host FP32 array.

```python
import ctypes as C
from examples.chapel.project_cuda import compile_projection

project = compile_projection(2, 3)
x = (C.c_float * 3)(1, 2, 3)
w = (C.c_float * 6)(1, 0, 0, 0, 1, 1)
assert list(project(x, w)) == [1, 5]

with project.resident(w) as run:
    assert list(run(x)) == [1, 5]
    x[0] = 4
    assert list(run(x)) == [4, 5]
```

#### Automatic width specialization

The compiler and Python adapter generate the candidates from the same
[`project.chpl`](../examples/chapel/project.chpl) source. The compiler
reports the selected form on stderr. The Python adapter exposes it in
the JSON summary and as `project.specialization`.

| Form | Chapel settings | Mapping |
|---|---|---|
| `dynamic` | Runtime reduction bound | Thread or warp |
| `fixed` | `-sfixedCols=N` | Thread or warp |
| `unrolled` | `-sfixedCols=N -sunroll` | Thread only |

The tuner tries 64, 128 and 256 threads per block for each mapping.
Up to 32 columns it compares 15 launches. Wider vectors use 12,
omitting full unrolling to limit code growth and tuning time. To keep
the runtime bound and compare only the six dynamic launches, pass
`--no-specialize` or `specialize=False` to `compile_projection`.

The tuner rotates the launch order over seven trials and checks every
output against exact integral dot products.
By default, each sample times 64 launches and one synchronization.
The timer excludes warmup, transfers, allocation and driver compilation.
The two reductions may round general floating-point inputs differently.

The tuner changes a block size, schedule or bound only for **a lower median
and at least six wins in seven paired trials**. Equal times count as
ties. Both checks use integer nanoseconds before rounding.

1. For each schedule, compare both 64 and 256 threads with 128. If both
   qualify, take the lower median. Equal qualifying medians favor 256
   by the lexical order of the profile keys.
2. Compare the selected thread and warp launches separately for the
   dynamic and fixed reductions. Keep the mapping
   from `--gpu-schedule=auto` unless the other one passes both checks.
   The starting point is one thread per row through 16 FP32 weights
   or 32 BF16/FP16 weights, then one warp per row.
3. Compare each specialization directly with the tuned dynamic launch.
   If both qualify, take the lower median and prefer fixed on a tie.
   If neither qualifies, keep the dynamic launch.

The JSON `comparison` object and Python's `project.comparison` explain
the choice. `block_wins` counts wins against 128 threads, and `threads`
gives the selected block size for each schedule. `auto_schedule` names
the starting schedule. `schedule_wins` and `fixed_schedule_wins` report
the thread and warp wins for each reduction. `candidates` gives the
launch selected for each form. `specialization_wins` counts wins over
the dynamic launch. Ties count for neither side.

The Python adapter defaults to `$XDG_CACHE_HOME/cfabric/chapel` or
`~/.cache/cfabric/chapel`. Compiled kernels live in `ptx/`. The
`profiles/` directory holds the measurements keyed by GPU UUID, compute
capability, driver API version, shape, formats, timing settings and
every candidate's PTX digest. Version 5 profiles also store the winning
launch in `selected`, for example `fixed-warp-128`. The checksum covers
the selection, key and raw timings. A hit checks the code and reuses the
measurements without launching any probes. Use `--retune` or
`retune=True` to replace a profile after a successful run. Changes in
clock settings or competing workloads can affect the measurements.

#### Rebuilding a tuned kernel offline

Use the file from the [native compiler run](#tuning-a-vector-projection-on-a-cuda-device)
with `--gpu-profile-out=projection.json`. To export the same format
from Python, pass `--profile-out` on the command line or use
`profile_out=...` and read `project.profile_path`.

```sh
python3 examples/chapel/project_cuda.py --rows 16384 --cols 33 \
  --weights BF16 --profile-out projection.json -o measured.ptx
```

Give that file to CFabric on the build machine. The native compiler
reads the profile directly and requires no GPU, CUDA driver or Python
interpreter. Existing JSON files from the tuner's `profiles/` directory
also work.

```sh
./cfabric --gpu=cuda --gpu-auto-loop --gpu-profile=projection.json \
  -o rebuilt.ptx examples/chapel/project.chpl
cmp measured.ptx rebuilt.ptx
```

CFabric checks the profile checksum, verifies the winner with the same
paired comparisons as the adapter, and restores the input and weight
formats, `fixedCols` and `unroll`. Omit `--gpu-schedule` and conflicting
settings. Before writing output, CFabric checks the generated PTX
against the measured kernel's
digest, including on a `--gpu-cache` hit. If compiler changes, source
edits or extra flags change the PTX, retune with the intended build.

The compiler reports `specialization`, `blocks`, `threads`, dimensions,
formats, device UUID, compute capability and driver API version on
stderr. Use that launch geometry with the recorded shape. The caller
is responsible for matching the target device. The generated PTX keeps
the five argument slots. The PTX performs no runtime check that the
stride matches a fixed or unrolled bound.

Version 1 vector profiles contain only dynamic trials. The compiler and
`--profile-in` still accept them. Ordinary tuning uses a separate version 5
cache entry so it can measure the additional kernels. Use a fresh profile
to enable specialization when moving an existing deployment to version 5.
If the launch changes, refresh any graph timings for that sequence.
Existing [deployment packages](#deploying-compiled-ptx-with-its-timings)
keep their original choice.

#### Measuring specialization against tuned dynamic bounds

The [Thor measurements](../bench/chapel_cuda_vector_specialization_thor.csv)
cover 72 profiles on a shared GPU. Each shape used FP32 inputs, one of
three weight formats, and seven batches of 64 launches per candidate.
A separate sweep timed each form again using the block size and mapping
chosen during tuning. The speedup is the fresh dynamic median divided
by the fresh selected median. It excludes compilation and tuning.

| Selected form | Profiles | Faster on fresh trials | Median speedup |
|---|---:|---:|---:|
| Dynamic | 59 | Same launch | 1.00× |
| Fixed | 8 | 7 | 1.09× |
| Unrolled | 5 | 2 | 1.00× |

Across the 13 changed launches, the median speedup was 1.06×. Three
passed both selection checks again, and four had slower fresh medians.
The largest gain was 2.33× for 16,384 rows of 31 FP32 weights. The
largest slowdown was 2.40× for 16,384 rows of eight FP32 weights.
Measure under representative load before deploying a profile.

```sh
for rows in 1024 16384; do
  taskset -c 6 python3 bench/chapel_cuda_specialization.py --compare-specializations \
    --rows "$rows" --cols 4 8 16 17 31 32 33 48 64 65 128 512 \
    --weights FP32 BF16 FP16 --repeats 64 --cache-dir "$HOME/.cfabric-chapel" \
    > "specializations-$rows.csv"
done
```

Use an empty cache directory for new tuning trials. `--runs N` repeats
the fresh sweep N times with the same profile. The `fresh_*_us` fields
give medians per launch. Each `_ns0` through `_ns6` column records a
batch time in nanoseconds. Unrolled fields are empty above 32 columns.

#### Checking vector choices on fresh trials

The dynamic-only [Thor comparison](../bench/chapel_cuda_vector_thor.csv) covers 66
profiles with 1,024 or 16,384 rows, 11 widths, FP32 inputs and three
weight formats. Each profile was reused for three fresh sweeps on a
shared device. Both selection rules used the same six sets of tuning
times. The paired rule changed 28 of the 66 launches.

| Choice | Medians alone | Medians and six wins |
|---|---:|---:|
| Block size other than 128 | 40 | 17 |
| Schedule different from `auto` | 16 | 10 |

Across the 84 fresh comparisons where the decisions differed, the
paired choice had a lower median 40 times and the original choice 44
times. The median ratio of original to paired time was 0.999×.
The paired rule made fewer changes. These runs showed no consistent
speedup. Check the shapes and loads you expect in production.

```sh
for rows in 1024 16384; do
  taskset -c 6 python3 bench/chapel_cuda_specialization.py --compare-policies \
    --rows "$rows" --cols 4 8 16 17 24 31 32 33 48 64 128 --repeats 128 \
    --runs 3 --cache-dir "$HOME/.cfabric-chapel" > "choices-$rows.csv"
done
```

Each row includes all six original timing series. The `fresh_auto`,
`fresh_median` and `fresh_paired` columns time the automatic kernel,
the fastest original median and the paired choice. Identical launches
share a single measurement. The `_ns0` through `_ns6` suffixes identify
trials. Divide the batch time by `repeats` for nanoseconds per launch.

#### Comparing profiles with automatic scheduling

The [earlier Thor measurements](../bench/chapel_cuda_autotune_thor.csv)
compare the median-only choices against `--gpu-schedule=auto` with 128
threads per block. The second pass reused all 66 profiles and collected fresh timing
samples for both kernels. Each value is the median of seven batches of
128 launches, with FP32 features. This comparison excludes tuning time.

| Rows × columns | Weights | Chosen schedule | Auto, µs | Tuned, µs |
|---|---|---|---:|---:|
| 16,384 × 17 | FP32 | Thread, 128 per block | 22.369 | 6.305 |
| 16,384 × 33 | BF16 | Thread, 128 per block | 24.980 | 8.378 |
| 1,024 × 128 | FP32 | Warp, 256 threads per block | 5.675 | 6.070 |

Tuning switched between thread and warp scheduling in 17 cases. Across
all 66 pairs, 42 were faster in the repeated measurement. The median
ratio of automatic to tuned time was 1.006×. The biggest gain was 3.55×
and the largest slowdown was 7%. Tuning pays off most for shapes that
run repeatedly and sit near a schedule crossover.

To compare the current tuner with automatic scheduling, run this loop
twice, keeping the same cache directory.

```sh
for rows in 1024 16384; do
  python3 bench/chapel_cuda_specialization.py --autotune --rows "$rows" \
    --cols 4 8 16 17 24 31 32 33 48 64 128 --repeats 128 \
    --cache-dir "$HOME/.cfabric-chapel"
done
```

### Short vector projections on Thor

For automatic CUDA selection, compile the ordinary vector projection once.

```sh
./cfabric --gpu=cuda --gpu-auto-loop --gpu-schedule=auto -sweightFormat=BF16 -o /tmp/auto.ptx examples/chapel/project.chpl
```

For a single contiguous row dot product, `auto` assigns one thread per
output up to 16 FP32 weights or 32 BF16/FP16 weights, then uses a warp.
At 16,384 or more rows the thread range extends to 48 columns, except
for FP32 width 32. This heuristic comes from the Thor autotuning samples.
Existing tuning profiles retain their original tie-break for replay.
A literal bound outside the crossover range such as `-sfixedCols=8` selects
the schedule at compile time. With a scalar argument as the bound, the
same kernel chooses once per launch before its grid-stride loop. The
choice changes FP32 summation order. For 128-thread blocks, launch
`ceil(rows / 128)` blocks for short rows or `ceil(rows / 4)` for long
rows. Either grid covers every row. Skip the launch for zero rows.

Use `--gpu-schedule=thread` to keep each reduction on one thread or
`--gpu-schedule=warp` for the default cooperative mapping. Partial
warps always use one thread per row. Automatic selection leaves other
reductions and matrix grids on their existing schedules. Explicitly
unrolled dots have no reduction to schedule.

Run the schedule comparison twice to exercise cache misses and hits.

```sh
python3 bench/chapel_cuda_specialization.py --schedules --cache-dir "$HOME/.cfabric-chapel"
```

The [schedule comparison on Thor](../bench/chapel_cuda_schedules_thor.csv)
used nine cached kernels, one per schedule and weight format, across
six widths. The launch grid followed the expected mapping above. The
automatic cutoff selected the faster of the two forced schedules at all
18 measured points. For 16,384 rows of eight BF16 weights, median launch
time was 5.770 µs with `auto`, 5.788 µs with `thread` and 27.088 µs with
`warp`. At 64 BF16 weights, `auto` took 37.179 µs and `warp` took
34.737 µs. Runtime dispatch and other work on the shared device can
affect timings. Measure the crossover for your workloads.

Run `python3 bench/chapel_cuda_specialization.py` with a CUDA device to
compare the dynamic reduction, a fixed bound and full unrolling. The
[Thor samples](../bench/chapel_cuda_specialization_thor.csv) use 16,384
rows, FP32 features and the indicated weight format. Each timing is the
median of seven batches of 256 launches after warmup. Timing includes
launch and batch synchronization, excludes JIT and transfers, and rotates
the case order between batches. Each trial checks all outputs against an
exact host reference. Other GPU workloads were running during the test.

The table gives dynamic time divided by unrolled time with 128 threads
per block. Values above 1 favor the unrolled version.

| Columns | FP32 | FP16 | BF16 |
|---:|---:|---:|---:|
| 4 | 4.66× | 4.61× | 4.61× |
| 8 | 3.54× | 3.77× | 4.93× |
| 16 | 2.21× | 3.74× | 3.44× |
| 32 | 0.82× | 1.48× | 1.46× |
| 64 | 0.59× | 0.62× | 0.60× |
| 128 | 0.40× | 0.34× | 0.38× |

With 128 threads, the dynamic reduction assigns a warp to each row and
the unrolled version assigns a single thread. At 127 threads, the fixed
reduction also uses one thread per row. Across the 18 shape and format
pairs, the median ratio of fixed to unrolled time at 127 threads was
1.00×. The short-row gains here come mainly from the work distribution.
Keep the warp reduction for long rows and measure both paths near the
crossover on the target device.

### BF16 input weights

The [mixed projection](../examples/chapel/project.chpl) with `-sweightFormat=BF16` takes read-only
`c_ptrConst(uint(16))` weights, FP32 inputs and FP32 outputs. Its typed
`extern proc __builtin_cfabric_bf16(bits: uint(16)): real(32);` declaration
selects the same conversion as C. CUDA loads a 16-bit word and shifts its
bits into the high half of an FP32 register. This preserves the BF16 bits
and needs only two-byte alignment. Accumulation and warp shuffles use FP32.

The frontend accepts the BF16 and FP16 conversion signatures and indexed
read-only storage. General `uint(16)` arithmetic and arbitrary extern
procedures remain unsupported. The device probe offsets the weight pointer by
one element and checks each row against an integer reference.

```sh
./cfabric --gpu=cuda --gpu-auto-loop --gpu-kernel=project -sweightFormat=BF16 -o /tmp/project-bf16.ptx examples/chapel/project.chpl
cc -O2 -DPROJECT_CUDA -DPROJECT_BF16 -Iinclude bench/chapel_project.c -L. -lcfabric -Wl,-rpath,"$PWD" -ldl -o /tmp/project-bf16
/tmp/project-bf16 /tmp/project-bf16.ptx
```

### Additional GPU schedules

* CUDA vector projections accept `--gpu-row-lanes=4`, `8` or `16` instead
  of `--gpu-schedule`. Launch full warps with enough threads for
  `rows * lanes`. Partial blocks use independent threads. These variants
  are separate from the existing tuning profile format.
* CUDA batched projections accept `--gpu-async-tiles` together with
  `--gpu-tensor-cores=packed`. Use the same packed weights and launch
  geometry. Two scratch pages require 8192 bytes per block. The pipeline
  requires aligned activation pairs, at least 32 columns and at most
  256 threads per block. Other shapes retain the synchronous path.
* In the MLX adapter, pass `cooperative="tune"` to `compile_kernel` for
  a dense tiled projection. It checks outputs, times seven batches of
  eight launches and caches the choice by input shapes on the returned
  function. Read `launch.timings_us` and `launch.schedules` for results.
  The first call synchronizes the device. Candidates include one thread
  per row and SIMD groups with 2, 4, 8 or 16 rows per tile. Enable
  `simdgroup_matrix=True` to include eligible matrix fragments on
  supported hardware. Standalone Metal callers can define
  `CFABRIC_ROW_TILE` and use the same divisor for the launch grid.

### HIP dense projections

Run `./cfabric --gpu=hip --gpu-auto-loop examples/chapel/project_batch.chpl -o batch.hip`.
For a direct row-major dot assignment with FP32 inputs, FP32, FP16 or BF16
weights and FP32 output, each group of 32 lanes owns one output row.
The group reuses each weight across up to four tokens. A block size
indivisible by 32 selects one thread per row. Use a one-dimensional
grid with 128 threads and ceil(rows/4) blocks as a starting point.
The shuffle tree can round differently from a serial sum.

Use `--gpu-schedule=auto` to choose 1, 8, 16 or 32 lanes according to
the column count. Force `thread` or `warp`, or use `--gpu-row-lanes=4`,
`8` or `16` instead. Set `--gpu-token-tile=1`, `2`, `4` or `8` to vary
weight reuse. The structured kernel keeps supported bias, scaling,
activation and residual operations in the same dispatch.

For RDNA3 wave32, try the following direct matrix grid with matching
packed inputs and no scalar epilogue.

```sh
./cfabric --gpu=hip --gpu-auto-loop --gpu-wmma -sinputFormat=FP16 -sweightFormat=FP16 examples/chapel/project_batch.chpl -o batch.hip
```

Both operands may also be BF16. The generated kernel selects WMMA on
gfx1100 through gfx1103 with full waves and positive dimensions divisible
by 16. Other shapes use the packed shuffle path. The fragment layout
follows [AMD’s RDNA3 WMMA guide](https://gpuopen.com/learn/wmma_on_rdna3/).
Hardware validation is pending.

The generated `cf_k_0` entry retains the HIP argument buffer ABI.
When embedding this source in a HIP translation unit, a wrapper can
instead call `cf_chapel_grid` with a private array of unsigned long long
slots in Chapel parameter order, avoiding a separate device argument upload.
Unsupported shapes and epilogues retain the generic lowering.

For several matrices in one dispatch, assign each a contiguous range
of blocks and call `cf_chapel_grid_at(args, blockIdx.x - first_block)`.
Cover every row with the initial grid for each matrix, as the stride
still uses the full dispatch size. All lanes in a block use the same matrix.

### Native Radeon gfx1030 through gfx1036 code objects

`./cfabric --gpu=gfx1030 --gpu-auto-loop examples/chapel/project_batch.chpl -o batch.hsaco`
emits a little-endian HSA v4 ELF directly. Select the matching gfx1030
through gfx1036 target to set both the machine flag and target metadata. This experimental target accepts
the six-parameter FP32 input, BF16 weights, FP32 output, int32 rows, columns
and batch signature, with the direct dense dot assignment. Other grids
fail compilation. The HIP source target remains separate.

Launch `cf_k_0` with 128 threads per block, one dimension, and one 192-byte
argument by value. Its first 32 bytes are device input and output addresses
(two uint64), columns, batch, matrix count and reserved zero (four uint32).
Append ten 16-byte slots, each a uint64 weight address and uint32 row count
and output offset in floats. Zero unused slots. Provide 1–10 matrices,
positive dimensions, nonoverlapping outputs, aligned dense spans smaller
than 4 GiB each and a grid of exactly the sum of ceil(rows/4) blocks.
Each matrix consumes the same input. A wave shares BF16 weights across
up to four tokens, with separate one-, two- and three-token tails. No runtime compiler
or device source library is required. Hardware qualification is pending.
