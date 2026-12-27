# Fab for parallel numerical programs

The goal is to read a model as mathematics, a worker as a sequence of ownership transfers and a schedule as a hardware decision. A programmer should be able to answer three questions locally. Which values can change? Which operations can overlap? When is the storage reusable?

This is a design and implementation order. Examples below show proposed syntax. [Current syntax](../../../docs/fabric-syntax.md) remains the contract for existing programs. Each new feature needs a working example, a rejected counterexample, a diagnostic with a source span and an execution test before it enters the manual.

## Current boundary and inference priority

Run the [Chapel numerical pilot](../chapel/PLAN.md) before committing to general Fab task syntax. Share the representation of domains, reductions, worker budgets and completion events. Use ReLU and projection to compare readability, diagnostics and generated code against C. The concurrency examples below remain proposals.

Classic Fab accepts `0..<n`, scoped `if` and `else` blocks and typed initializers such as `v: f32 = sum(k in K, x[k] * w[k])`. These lower to ordinary loops. The shared CPU compiler can dispatch proven independent array loops with i64 indices over zero-based unit ranges bounded by i32 extents. It uses contiguous chunks for these ranges. The [Fab tests](../../../tests/frontends/fab/test_fab.py) exercise indexed sums, parallel ReLU and conservative fallback.

For inference, implement typed views and the portable projection below before general task syntax. Keep output axes, reduction order, read effects and layout constraints visible until scheduling. Model code calls an `op`. A `kernel ... implements linear` declaration may refine its execution under checked guards. Compare direct and contiguous schedules in both Fab and C before adding device-specific syntax.

## The first three programs

### A vector operation

```fab
axpy[N](a: f32, x: read Tensor[f32, [N]], y: mut Tensor[f32, [N]]):
    parallel for i in 0..<N:
        y[i] += a * x[i]
```

The two arguments must have the same length. Each iteration owns one element of y. A CPU can execute this as a scalar loop, vector instructions with a masked tail or disjoint chunks on a pool. A GPU can use one lane per element. Zero length touches no memory. Passing overlapping x and y fails before the first write. An intentional in-place algorithm can take one mutable view.

### A decoder block

```fab
block[T, H](x: read Tensor[bf16, [T, H]], w: read Weights[H],
            cache: mut LayerSlots, pos: read Tensor[i64, [T]]):
    h := rms_norm(x, w.input_norm)
    parallel:
        q := rope(linear(h, w.q), pos)
        k := rope(linear(h, w.k), pos)
        v := linear(h, w.v)
    cache.append(k, v)
    y := x + linear(causal_attention(q, cache, pos), w.out)
    z := rms_norm(y, w.post_norm)
    return y + linear(silu(linear(z, w.gate)) * linear(z, w.up), w.down)
```

Each binding in a parallel block reads the enclosing scope and becomes visible after the join. The three projections can fuse into one operation. The cache update must precede attention. The compiler should report which data dependence prevents a requested fusion. Library functions define attention, weight layouts, position encodings and cache policy. The compiler only needs their shapes, effects and legal implementations.

### A bounded queue

```fab
protected Queue[T, capacity]:
    items: Ring[T, capacity]
    closed: bool = false

    push(value: move T) -> Result[Unit, T] when closed or not items.full:
        if closed:
            return err(move value)
        items.push(move value)
        return ok(unit)

    pop() -> T? when closed or not items.empty:
        return items.pop_optional()

    close():
        closed = true
```

This example assumes an infallible positive-capacity ring initialized empty. A blocked sender retains ownership until transfer. Closing wakes every waiter. A rejected send returns its input. Receivers drain queued items before seeing end of stream. Guard checking and mutation form one critical section. No check-then-act race is exposed to the caller. Reuse the semantics tested by [Ada's mailbox](../../../examples/ada/mailbox.adb) and add close, deadline and cancellation cases.

## Language contract

### 1. Types, dimensions and storage

* Introduce generic type, integer and dimension parameters. Infer dimensions from arguments, unify repeated names and support explicit constraints such as divisibility. Distinguish runtime sizes from `comptime` specialization. Compiling a new sequence length must not require a new binary.
* A tensor value has element type, rank, shape, layout and address space. A view carries a storage identity, byte extent, offset and strides. Fixed sizes can disappear after checking. Use checked arithmetic for products, strides, offsets and allocation rounding. Define rank-zero, zero-sized and partial-tile behavior.
* Keep `[T]`, existing raw pointers and their C ABI compatible. Add bounded slices, multidimensional indexing, half-open slicing, transpose, split, reshape, broadcast and explicit contiguous copies. A reshape that needs a copy must say so. Broadcast and overlapping views are read-only unless a dedicated reduction combines writes.
* Add explicit allocation in arenas, alignment and placement. Separate physical representation from logical type. Support FP32, FP16, BF16, signed and unsigned integers first. Describe FP8, FP4 and packed integer formats with scale type, group size, axis, zero point, packing order and rounding. Require explicit narrowing and saturation policies.
* Define `@` for matrix products at multiplicative precedence, left associative. Keep `*` elementwise. Make rank promotion and broadcasting explicit initially. Support tuple returns, destructuring, named arguments and multiline expressions inside delimiters. Preserve `:=` for binding and `=` for assignment.

### 2. Ownership and effects

| Contract | Permitted operation | Reject |
|---|---|---|
| `read` | Share immutable views within their lifetime | A conflicting mutation, free or escaping borrow |
| `mut` | Read and write exclusively, split into disjoint subviews | Overlapping writers or access via a suspended parent |
| `write` | Initialize a complete output region | Reading before initialization or returning partial storage as initialized |
| `move` | Transfer exactly one owner | Reuse after transfer, duplication or an unhandled transfer failure |
| In-flight lease | Retain storage until an event completes | Free, remap or recycle while any device still uses it |

Track storage origins through fields, views, function returns, branches, loops, task captures and deferred cleanup. Check ownership on every exit. A moved value must be consumed consistently at joins or represented explicitly as optional. Evaluate the return expression before running cleanup in reverse order. Check early return, loop exits, errors and cancellation. Audit existing `defer` behavior before relying on it for resource safety.

Infer reads, writes, allocation, escape, blocking, I/O, synchronization and device submission in private functions. Require explicit public effects where callers need independent checking. Unknown external calls prevent reordering. Unsafe code must isolate raw address conversion and declare alignment, lifetime and effects. Validate C input descriptors before exploiting no-alias facts. Never manufacture disjointness by inserting `restrict`.

### 3. Parallel loops, SIMD and reductions

* Keep ordinary loops ordered. Explicit `parallel for` promises iteration independence. Prove non-overlap statically or emit a checked precondition before dispatch. Reject unprovable recurrences with the conflicting access pair. An optional optimization of a serial loop may fall back to serial execution. A failed explicit safety check cannot silently change semantics.
* Start with contiguous ranges. Extend to Cartesian products, tiles, ragged segments and grouped experts. A checked partition operation can establish that dynamic indices are unique. Repeated indices require a declared combine operation or explicit atomic update.
* Infer uniform values and lane-varying values. Provide explicit lane masks, active-lane counts, predicated memory operations, gather, scatter, shuffle, scan, ballot and subgroup reductions. Inactive lanes cannot access out-of-range memory. Avoid hard-coded warp widths in portable code.
* Give reductions an identity, accumulator type, combine operation and order. Define empty inputs, signed zero, NaN handling and tie-breaking. Use `argmax` on value/index pairs to preserve the earliest index across tile boundaries. Distinguish source order, fixed reproducible trees and relaxed reassociation. Make fast math, contraction, flush-to-zero and approximate transcendental functions explicit.
* Keep a scalar reference for every operation. A strict sum cannot silently acquire a new reduction order. Report the numerical policy in diagnostics, generated code metadata and tuning keys.

```fab
op linear[M, K, N](x: Tensor[f32, [M, K]], w: Tensor[f32, [K, N]])
    -> Tensor[f32, [M, N]]:
    return tensor[m in M, n in N]:
        yield sum(k in K, x[m,k] * w[k,n])
```

The schedule chooses tile extents and reduction tree within the declared policy. A split along K requires private partials and a final combine. Splitting only M or N gives disjoint outputs.

### 4. Tasks, synchronization and failure

* A task scope owns all children. Spawn only with immutable shared data, disjoint mutable regions or moved owners. Join before leaving the scope, including on errors. No implicit detached workers. Propagate deadlines and cancellation. On failure cancel siblings, drain children, run cleanup and report errors in stable child order.
* Introduce bounded typed channels with blocking and nonblocking send/receive, close and deadline-aware selection. Specify a linearization point for a send racing close or cancellation. A value is either delivered once or returned once. Never hold a protected object while awaiting a task, callback, I/O or device event.
* Protected state is private. Guards must be pure and inspect only protected state and immutable inputs. Recheck guards under the mutex after every wakeup. Start with one lock per object. Forbid nested blocking entry calls. Specify fairness separately from mutual exclusion. Use the existing Ada and V frontend behavior as differential fixtures where semantics agree.
* Specify happens-before edges for task start and join, channel handoff, protected operations and device events. Isolate low-level atomics in a library with explicit ordering, scope and supported widths. Forbid mixing ordinary and concurrent atomic access to the same storage. A workgroup barrier must be reached uniformly by participating lanes.
* Use a persistent bounded executor. Let the host supply a thread budget, affinity policy and an executor through the C ABI. Nested work helps drain runnable tasks or runs inline. Avoid oversubscription and starvation when all workers wait for children. Keep blocking I/O off the compute pool. Provide a deterministic single-worker replay mode.
* Reference counting is a runtime choice. Reuse a page only after its last CPU reader and device event finish. Check slot generations on late completion. Cancellation suppresses publication but cannot release a pending device borrow. An uncertain device state must quarantine storage until teardown proves it safe.

### 5. Devices, placement and scheduling

Separate algorithm and schedule. A schedule can tile, reorder independent axes, vectorize, fuse, unroll, split reductions, choose scratch storage and pipeline copies. Verify legality after each transformation. Reject unsupported mandatory schedules at compile or bind time. For hints, report the fallback and reason.

```fab
pipeline decode(batch):
    on gpu(0): layers[0..<12](batch)
    on gpu(1): layers[12..<24](previous)
    on gpu(2): layers[24..<36](previous)
```

Each stage consumes the preceding result. Independent microbatches may overlap up to a declared capacity. Show all transfers and temporary lifetimes in the schedule report. Require explicit copy or shared-memory capability across address spaces. Model asynchronous submission as moving access rights into a completion handle. Support event dependencies without a global device fence.

| Execution resource | Lowering requirements |
|---|---|
| ARM64 and x64 | Scalar fallback, runtime feature checks, NEON and SSE2 first, wider and scalable vectors where qualified |
| NVIDIA | PTX grid and block geometry, shared memory size, warp collectives, typed matrix fragments and stream events |
| AMD | HIP launch geometry, wave-size queries, local scratch and matrix capabilities |
| Apple | Metal threadgroups, SIMD-group operations, command batching and explicit visibility of shared buffers |
| Multiple devices | Placement, peer copies, staged transfers, bounded pipelines and collectives with checked participant sets |

Keep remote inference services behind a typed request protocol. A remote endpoint cannot dereference a local view. Distributed tensor execution needs a distinct transport with serialization, topology, collective ordering and failure semantics. Keep vendor compilation visible in build manifests. A strict CFabric-only mode must reject backends requiring another compiler at runtime.

### 6. Training, specialization and tooling

* Provide library operations for normalization, matrix multiply, softmax, attention, rotary positions, embedding lookup, scatter-add, top-k, sampling and quantized packing. Define their shape, dtype, alias, numerical and gradient contracts independently of one model.
* Add reverse-mode differentiation for pure tensor regions. Support explicit custom derivatives, frozen parameters, gradient accumulation, recomputation and mixed-precision loss scaling. Treat mutation, I/O, sampling and transfers as differentiation boundaries unless an explicit rule exists. Use indexed random streams so scheduling cannot change the sample assigned to a request.
* Specialize trusted generic functions by target capabilities, layout, dtype and bounded shape buckets. Limit compile-time work and variant count. Provide a generic fallback. A cache entry includes compiler, target, schedule, numerical policy and ABI versions. Never evaluate downloaded model code as a compile-time expression.
* Allow small typed transformation passes to consume and produce verified operations. Typed Forth can prototype these passes using stack effects and ownership checks. Keep one verifier for all frontends. Provide named stages and source-level traces so reading a model never requires reading a stack program.
* Extend `--explain-parallel` with source location, dependence proof, runtime checks, vector width, reduction order, worker count, chosen device, transfers, fusion and rejected alternatives. Distinguish scheduled work from measured active workers. Preserve spans through generated C and fused kernels. Add formatter, hover, completion and diagnostics for the new syntax.

## Implementation inside CFabric

Today [fab_compile_pipeline](fab_synth.c) lexes Fab, emits C text and calls the existing C pipeline. Keep this path as the compatibility oracle. The present string-based type mapping and fixed prelude cannot carry shape relationships, task captures or asynchronous lifetimes. Introduce the following pieces incrementally.

| Layer | Work and boundary |
|---|---|
| [Lexer](fab_lexer.c) and [tokens](fab.h) | Track source ranges, add the matrix operator and delimiter-aware continuation. Use contextual keywords to preserve existing identifiers. |
| Fab parser and checker | Parse new function bodies into typed nodes before emission. Intern types and dimension expressions. Resolve overloads, access modes and effect summaries. Keep independent modules for shapes, loans and task scopes. |
| Shared tensor and parallel IR | Store typed values, storage regions, operations, nested iteration domains, dependencies and provenance in compact indexed tables. Separate logical values from physical buffers. Verify before and after rewrites. |
| Dependence and lowering | Reuse [memory effects](../../ir/memory_effects.h), [affine analysis](../../ir/affine.h) and [access windows](../../ir/dependence.h). Their finite coefficient ranges require conservative failure or widened checked math for large tensors. Lower verified tiles into the existing netlist and device emitters. |
| Execution | Extend [parallel dispatch](../../ir/parallel_dispatch.inc) with an executor interface. Share queue and task primitives with other frontends. Keep device capability queries and event completion in the GPU runtime. |
| Interoperability | Version C descriptors for views, buffers, events and errors. Test offsets, strides, alignment, symbol visibility and ownership across native objects, JIT and embedded API calls. Keep existing scalar exports stable. |

Avoid building a second optimizer inside Fab. A change that benefits equivalent C, Fab and Rust expressions belongs in shared analysis where possible. If one frontend loses a bound or type before reaching that analysis, repair its lowering. Never infer language safety from a successful vectorization.

## Delivery and proof

Each row ends in a runnable program. For inference, prioritize steps 0, 1, 2 and the projection in step 4. Structured host tasks can proceed independently.

| Step | First working program | Required evidence |
|---|---|---|
| 0. Existing loop parity | FP32 dot product in ordinary Fab and C | Preserve simple range bounds through C lowering. Compare scalar and SIMD output, tails and generated vector instructions. Keep compound bounds and reversed comparisons correct. |
| 1. Typed views | Serial AXPY | Shape inference, checked views and C ABI round trip. Reject aliasing, overflow, uninitialized output and escaped borrows. |
| 2. Parallel tiles | AXPY and row reductions | Serial, SIMD and pooled plans agree under the selected numerical policy. Reject overlapping writes. Show real worker participation for a large case. |
| 3. Structured tasks | Bounded producer and consumer | Close while full, cancellation during send, injected worker failure, nested joins and deterministic shutdown. No lost or duplicated IDs. |
| 4. Tensor scheduling | Tiled projection and fused QKV | Match layer outputs against the reference. Record scratch peak, bytes transferred, launches and throughput. No steady-state compilation or allocation. |
| 5. Device lifetimes | Paged attention and 61-way argmax | Test nonuniform inputs, odd tails, ties, NaNs, stale events, device loss and divergent barriers on each supported device. |
| 6. Placement | Two-stage decoder | Exercise delayed stages, cancellation and bounded backpressure. Match one-device results and expose transfer costs. |
| 7. Differentiation | Train a low-rank adapter | Finite-difference checks, frozen weight equality, loss decrease, replay after checkpoint restore and memory bounds. |

Run [Fab tests](../../../tests/frontends/fab/test_fab.py) alongside the C, parallel, Ada, Typed Forth and GPU suites. Cover empty ranges, one element, lane width minus and plus one, misalignment, repeated indices and dimensions exceeding 32-bit byte offsets. Add compile-fail tests that check both the offending access and its origin. Exercise worker counts 1, 2 and the host budget, queue capacities 1 and 4, cancellation at every handoff and many repeated sessions.

For each optimization, retain the smallest failing source, a correctness oracle and a before/after benchmark. Collect independent runs on the same machine and publish distributions for latency, throughput, allocations, thread creation and peak memory. A vector opcode is evidence of lowering. Only a timed workload establishes a speedup.
