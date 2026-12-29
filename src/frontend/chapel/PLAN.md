# Chapel numerical frontend

**Status — experimental.** The [dedicated frontend](../../../docs/chapel.md)
replaces MicroChapel. It uses a lexer, typed syntax tree and internal C
lowering. Stages 1 through 3 and the CUDA parts of stage 5 are partially implemented. The [frontend
tests](../../../tests/frontends/chapel/test_chapel.py) cover scalar exports,
domain iteration, borrowed and reindexed views, constrained overloads,
promotion, reductions, scans and diagnostics. The [CUDA tests](../../../tests/backends/gpu/test_cuda_tiles.py)
exercise device residency, block synchronization and tuning on supported GPUs.
Retain the original [native and Verilog cases](../../../tests/frontends/micro/test_micro_conformance.py)
as regression fixtures.

## Standard Chapel compatibility

Target unmodified Chapel source. The numerical subset describes implementation
order. Keep the upstream grammar, type rules, array semantics, task intents,
synchronization and memory model. Track language features, standard modules
and unstable upstream APIs separately. An unimplemented feature is a CFabric
limitation. Give it a distinct diagnostic from an invalid Chapel program.

Keep tensor encodings, tuning policies and completion handles in ordinary
modules with explicit contracts. Reserve backend intrinsics for library
implementations. Provide portable reference paths for conformance fixtures.
Do not require CFabric annotations or Fab syntax in Chapel source. Extra
ownership and race diagnostics are opt-in checks.

The optional [`@tune` attribute](../../../docs/chapel.md#cfabric-extension-for-source-level-tuning)
is CFabric-specific. Keep the equivalent command-line parameter search
available to unmodified Chapel programs. Regular compilation must not
benchmark hardware.

## First vertical slice

The [executable ReLU test](../../../examples/chapel/relu.chpl) wraps the
following operation in a procedure and checks each result. A separate C
harness calls an exported scalar procedure through the internal Linux
ARM64 linker. A checked array ABI for C callers remains open.

```chapel
const n = 1048579;
const D = {0..<n};
var x, y: [D] real(32);
forall i in D do x[i] = (i % 31 - 15):real(32);
forall i in D do y[i] = max(x[i], 0.0:real(32));
```

Use the same finite inputs as the Fab ReLU experiment. Measure initialization
and kernel time separately. Repeat with zero, one, odd and vector-sized
extents, runtime bounds and one and four workers. Inspect dispatch and
generated code. An accepted loop that always runs serially does not
demonstrate parallel lowering.

## Implementation order

| Stage | Implement | Evidence before expanding |
|---|---|---|
| 1. Typed core | Tokenizer, source spans, scopes, procedures, scalar types, casts, `param`, inclusive and half-open ranges | Existing integer examples, shadowing, empty ranges and signed boundary cases. Reject unsupported types and capture intents. |
| 2. Arrays | Rectangular local domains, rank, lower bounds, contiguous storage, indexed reads and writes, checked C views | Serial ReLU, nonzero origins, mismatched domains and checked byte offsets. Reject unsupported slices explicitly. |
| 3. Data parallelism | `forall` over rectangular domains, read-only captures, disjoint writes, `+ reduce`, then slices and scalar promotion | Parallel ReLU, dot, RMSNorm and FP32 projection. Check tails, overlapping views, empty identities, reduction accuracy and temporary bytes. |
| 4. Tasks | `cobegin`, `coforall`, scoped joins and explicit task intents, then atomics, `sync` variables and asynchronous tasks | Match join scope and capture behavior. Stress bounded pools, blocking, shutdown and cancellation through runtime calls. |
| 5. Devices | GPU placement, buffer residency, copies, launch geometry, events and device capability queries | Execute the same projection on each supported device. Record emitted, loaded, run and benchmarked separately. |
| 6. Multiple locales | Placement, transport, remote access and distributions only after local execution is useful | Measure communication and prove placement and data ownership across processes. Keep HTTP providers outside the locale model. |

Use the Chapel 2.11 specifications for [data parallelism](https://chapel-lang.org/docs/language/spec/data-parallelism.html)
and [task synchronization](https://chapel-lang.org/docs/language/spec/task-parallelism-and-synchronization.html)
as the initial compatibility baseline. Pin the matching upstream compiler for
differential tests outside the product build. Compare legal observable
results, allowing unspecified task order. Publish a supported-feature table
and track known differences. Test unchanged positive and negative programs
with both compilers before claiming support for each feature. Defer custom distributions,
general iterator protocols and broad module compatibility.

## Shared lowering with Fab

* Keep a typed representation of ranges, domains, views, access regions,
  captures, reductions, task joins and placement before generating scalar
  loops. Give each view an owner, offset, extents, strides and memory space.
  Preserve logical lower bounds when converting to zero-based offsets.
* Distinguish data-parallel iteration from a task per iteration. A reduction
  carries its identity, accumulator type and permitted evaluation orders.
  Never infer permission to reassociate a strict floating-point expression
  from the device or thread count.
* Keep optimization eligibility separate from program validity. Failure to
  prove disjoint writes cannot by itself invalidate a Chapel loop. Guard
  optimized paths where needed. Test a valid indirect permutation that the
  affine analysis cannot prove. A serial implementation of a serializable
  `forall` is permitted. Preserve task creation and synchronization for
  `coforall`, including iterations that depend on each other for progress.
  A task join alone cannot release a buffer still in use by a device.
* Extract reusable scheduling and worker logic from the [C loop implementation](../c/c_synth_par.inc)
  behind a typed interface. Share the [dispatcher](../../ir/parallel_dispatch.inc)
  and a bounded executor with [Fab](../fab/PLAN.md). Keep syntax, task
  intents and defaults in each frontend. Show rejected optimizations in
  diagnostics with the original source location.
* Reuse the [GPU paths](../../../docs/gpu-targets.md). Upstream
  [GPU support](https://chapel-lang.org/docs/technotes/gpu.html) does not
  establish CFabric support. Track vendor compilation separately from
  direct binary loading, including in-process compilation on Metal.

## Decision point

After stage 3, compare Chapel, Fab and C on identical layouts, inputs,
math policies, schedules and worker budgets. Inspect generated instructions,
allocations and intermediate traffic. Keep shape contracts, packed weights
and kernel selection in shared libraries or IR where possible. Add Fab
syntax when an actual operation or safety check justifies the difference.
Do not require full Chapel compatibility to ship local inference.
