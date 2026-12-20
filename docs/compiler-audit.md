# CFabric compiler decision register

Reviewed 2026-12-21 on macOS ARM64. Base revision `7f5510aa`. The working tree changed during review. The optimizer sources observed during benchmarking had SHA-1 prefixes `c4459d34921c` (opt.c) and `ffe4e2647aa7` (opt_ifconv.inc). Rebaseline on a pinned revision before comparing patches.

**Update on 2026-12-21.** A01–A09 have implementation commits and native regression checks. Their evidence describes the original build. See the [decision log](#decision-log), [API tests](../tests/integration/test_api_lifetime.py) and [parallelism review](#parallelism-review). The decision log records follow-up parallelism changes.

Scope covers the public C API, C frontend, shared optimizer, register allocation, backend dispatch, JIT, and in-process linker. The execution probes cover native ARM64. Other languages and targets need separate conformance runs. [Earlier review](../SMELLS.md) refers to a different revision. Its findings are historical and are not assumed to be open.

**How to decide** — High means observable incorrect or ambiguous results, medium means a contract, scalability or maintenance issue, low means cleanup or measurement. Each row is an independent proposal. Replace Open with Accepted, Deferred or Rejected and link the ID to a dated entry in the decision log below. Mark Verified only after recording the check and revision.

## Public API and linker

| ID | Priority | Evidence and consequence | Proposed decision and acceptance check | Decision |
|---|---|---|---|---|
| A01 | High | **Reproduced.** A saved JIT function returned 19 before linking and 73 afterward. The linker resets length and reuses the current buffer without reserving the linked extent at the [JIT cursor](../src/api.c). See [link start](../src/link_api.c) and [finish](../src/link_api.c). | Give each live image its own reserved code range and stable base. Test compile → link → compile and relink, calling every retained entry after each step. Document which operations retire link results. | [Verified](#decision-log) |
| A02 | High | **Reproduced.** On a failed compile, [lookup](../src/api.c) returned a pointer for a parsed function. A failed second translation unit also left [main and symbols](../src/link_api.c) visible. Neither result had completed publication. | Publish only after successful finalization. Choose empty lookup or last successful image on failure. Test parse, emit and link errors without executing unpublished addresses. | [Verified](#decision-log) |
| A03 | High | **Reproduced.** Two external definitions of main linked successfully. [Entry selection](../src/link_api.c) picked the last, while [symbol lookup](../src/runtime.c) picked the first. | Reject duplicate strong definitions with both paths. Preserve legal file-local duplicates and handle tentative data separately. Reverse input order and check both serial and parallel paths. | [Verified](#decision-log) |
| A04 | High | **Reproduced.** The [arena accessors](../src/api.c) combine the linked arena base with the final unit's size and symbol offsets. A global at byte 16 was reported at byte 0. [Link layout](../src/link_api.c) already computes absolute offsets. | Publish an image-wide extent and object index. Keep occupied bytes distinct from span for sparse links. Verify base + offset against linked addresses and test reset across units without clearing strings or runtime metadata. | [Verified](#decision-log) |
| A05 | High | **Reproduced.** A [link-only define](../src/link_api.c) affected the next independent compile through the [preprocessor](../src/frontend/c/c_lexer.c). Only flags are restored on normal return. | Scope defines and include directories to the operation, keeping explicitly persistent API settings. Test success and failure followed by a clean compile. | [Verified](#decision-log) |
| A06 | High | **Reproduced.** [link_add_define](../src/link_api.c) silently drops definition 65. It also clips long names and values. The build can succeed with different source semantics. | Validate input before changing compiler state. Reject overflow with the offending index or grow storage. Test 64 and 65 entries plus exact field boundaries. | [Verified](#decision-log) |
| A07 | Medium | **Design limit.** [The API](../include/cfabric.h) requires external serialization. [Compiler state](../src/ir/cfabric_ir.h), [link state](../src/runtime.c) and [optimizer scratch](../src/ir/opt.c) have separate lifetimes. Moving only g_cf leaves shared state. | Introduce an opaque session gradually, starting with options, diagnostics and published results. Keep legacy wrappers. Test two interleaved sessions before promising concurrent compilation. | [Verified](#decision-log) |
| A08 | Medium | **Design limit.** The default [4 MiB code slab](../src/ir/cfabric_ir.h) advances monotonically. [Per-unit data](../src/ir/codegen.c) is retained for pointer validity. The public API has no retirement operation. | Offer opt-in session or whole-image destruction with explicit pointer invalidation. Test bounded repeated create/compile/destroy cycles and retained pointers in another session. | [Verified](#decision-log) |
| A09 | Medium | **Source review.** [Unresolved links](../src/link_api.c) direct embedders to stderr. [Error retrieval](../src/api.c) exposes one mutable string, so hosts cannot reliably associate diagnostics with files and phases. | Add a diagnostic callback with stage, path, position when available and message. Keep the string accessor. A host should identify an unresolved name without capturing stderr. | [Verified](#decision-log) |

## Optimizer, limits and performance

| ID | Priority | Evidence and consequence | Proposed decision and acceptance check | Decision |
|---|---|---|---|---|
| P01 | Medium | **Measured.** Optimization took 51–70% of the median phase sum on three C examples. [Initial and post-inline sequences](../src/ir/opt.c#L2280) repeat similar passes. The timings do not establish that any invocation is redundant. | Count invocations, changed functions and nodes visited by round. Share the common sequence with explicit exceptions. Compare generated code, compile time and runtime before skipping any work. | Open |
| P02 | Medium | **Source review.** [One volatile or checked access](../src/ir/opt.c#L2273) restricts most early transformations for the whole function. [Loop passes](../src/ir/opt.c#L2468) also skip it. | Measure affected functions first. Permit only proven independent rewrites. Differential tests must preserve volatile access order, count and checked trap paths. | Open |
| P03 | Medium | **Design limit.** [65,534 nodes and 8,192 cores](../src/ir/cfabric_ir.h#L23) constrain resident IR. [Object batching](../src/ir/cfabric_ir.h#L1394) is conditional on target and mode. Growing text buffers does not widen wire IDs. | Report peak nodes per function and unit. Test many small functions separately from one oversized body. Prefer extending batching before widening every node. | Open |
| P04 | Medium | **Source review.** [Above 2,048 basic blocks](../src/ir/pnr.c#L703), allocation switches to [conservative loop handling](../src/ir/pnr.c#L879). Spill or runtime cost remains unmeasured. | Count fallback use, spills and frame bytes near the boundary. Consider variable-size scratch only if the fallback matters. | Open |
| P05 | Medium | **Source review.** [Fixed link slices](../src/ir/cfabric_ir.h#L1642) reserve 512 KiB code and 256 KiB data per unit. A failed parallel attempt [restarts serially](../src/link_api.c#L475). The 64 MiB arena and 1 MiB reserve [exclude more than 252 units](../src/link_api.c#L199) regardless of actual size. | Trace eligibility, fallback reason and discarded work. Benchmark uneven units and 252/253 tiny inputs before choosing size classes or a different layout. | Open |
| P06 | Medium | **Source review.** The [architecture](architecture.md#L5) promises zero default heap allocation, yet [native pruning](../src/ir/opt.c#L2396) allocates two arrays and [library data](../src/ir/codegen.c#L37) can allocate per unit. | Define the guarantee by mode and stage. Count allocations for a tiny C function and one with globals. Use reusable scratch if heap-free compilation is a requirement. | Open |

## Compiler boundaries and verification

| ID | Priority | Evidence and consequence | Proposed decision and acceptance check | Decision |
|---|---|---|---|---|
| D01 | Medium | **Source review.** [Pre-opt validation](../src/ir/opt.c#L2180) ignores the [boolean result](../src/ir/netlist_dump.c#L129). The post-opt call runs only in the [no-opt branch](../src/ir/opt.c#L2233). [LLVM](../src/ir/codegen.c#L158) already treats failure as fatal. | Propagate validation errors consistently. Validate after real optimization in tests and debug builds. Exercise invalid indices in an internal fixture and ensure emission never starts. | Open |
| D02 | Medium | **Source review.** [C lowering](../src/frontend/c/c_synth.c#L2256) directly schedules ARM64 object workers and [saves bodies](../src/frontend/c/c_synth.c#L1780) through ARM64 hooks. This couples parser changes to one target's scheduling. | Extract a body-batch interface with serial and worker consumers. Require deterministic object comparisons and measure worker overlap on large inputs. | Open |
| D03 | Medium | **Source review.** [Dispatch](../src/ir/codegen.c#L223) defaults to x64 for any unhandled native target. [JVM](../src/ir/codegen.c#L206) and LLVM finish later, so the common timer stops before their artifact is written. | Make x64 explicit and reject unknown targets. Record capabilities and final emission timing per backend. Test every compiled-in target and an unknown ID. | Open |
| D04 | Medium | **Source review.** [Frontend profiles](../Makefile#L10) exist, but [CORE_SRCS](../Makefile#L61) still lists cross-target emitters unconditionally. A C-only selection still builds unrelated backends. | Prototype a host-JIT backend selection with explicit unsupported-target errors. Compare clean build time, library text, resident memory and exported ABI against the full build. | Open |
| D05 | Low | **Source review.** [Unit transitions](../src/ir/cfabric_ir.h#L1201) only assign a value. The [no-opt exit](../src/ir/opt.c#L2233) bypasses the normal optimized marker. State alone cannot prove pass prerequisites. | Define legal skipped stages and assert transitions in debug builds. Cover no-opt, discovery, batches and deferred emission. | Open |
| D06 | Low | **Source review.** [Architecture inventory](architecture.md#L30) still describes a 16 MiB arena and old paths. [Implementation](../src/ir/cfabric_ir.h#L179) uses 64 MiB. The [ABI comment](../src/ir/cfabric_ir.h#L1211) also predates multiple narrow targets. | Update docs from tested target and capacity data. Check internal links and compare the documented data model with target helper tests. | Open |

## Evidence for review

Rebuilt with `make -j6 cfabric lib`. The native library integration checks in `python3 tests/integration/test_libcfabric.py` passed. The host Python skipped x64 in-process loading. These probes extend the [existing link-then-compile check](../tests/integration/test_libcfabric.py#L313).

| Probe | Minimal sequence | Observed on this build |
|---|---|---|
| A01, A04, A05 | Compile `int old(void){return 19;}`, save old. Link two files in order with `LINK_ONLY=42`. First contains `int a=1; int main(void){return 73;}`, second contains `int b=1; int second(void){return 73;}`. | old and linked main had the same address. old returned 73. cf_data_size was 4 and cf_link_data_size was 32. cf_global_offset returned UINT32_MAX for a and 0 for b. Linked addresses were at offsets 0 and 16. |
| A05 | After that link, compile a function returning LINK_ONLY with a guarded default of 7 via #ifndef. | Returned 42. |
| A02 | Compile `int partial(void){return 23;} int nope( {`. Separately link a valid main followed by a file containing `int bad( {`. | Both calls returned −1. cf_get_fn for partial, cf_link_entry and cf_link_get_fn for main were non-null. No failed result was executed. |
| A03 | Link two files each defining main, returning 1 and 2 respectively. | Success. cf_link_entry returned a function yielding 2 and cf_link_get_fn for main yielded 1. |
| A06 | Link a main returning FLAG64 with a guarded default of 0. Supply FLAG0=1 through FLAG64=1 in ascending order. | Success. main returned 0. |

### Timing baseline

Milliseconds, 11 fresh processes per input with `CF_LINK_TRACE=1 ./cfabric --emit-only <path>`. Each column is a median. The final column takes the median of per-run sums, so rounding and independent medians can differ. These figures exclude process startup and generated-program runtime.

| Input | Lex | Synthesis | Optimize | Allocate | Emit | Phase sum |
|---|---:|---:|---:|---:|---:|---:|
| examples/c/gameboy/gb_cli.c | 0.71 | 0.86 | 6.59 | 0.73 | 0.46 | 9.38 |
| examples/c/sudoku_dlx.c | 0.21 | 0.51 | 2.53 | 0.32 | 0.18 | 3.83 |
| examples/c/raytracer.c | 0.12 | 0.19 | 0.48 | 0.09 | 0.07 | 0.94 |

A separate Game Boy run with `CF_OPT_TRACE=1` attributed 1.30 ms to constant folding and strength reduction, 1.22 ms to inlining, 0.75 ms to CFG peepholes and 0.67 ms to global hoisting. Treat these as profiling leads. For independent functions of the form `int fN(void){return N;}`, median phase sums at 250, 500, 1,000, 2,000 and 4,000 functions were 0.48, 0.77, 1.37, 2.61 and 4.97 ms. This workload showed roughly linear scaling.

## Parallelism review

The measurements separate queued library builds, multi-file compilation, single-object compilation and generated-program execution. Each has a different unit of work and a different correctness boundary. See [compiler workers](compile-parallelism.md) and [program parallelism](parallelism.md).

### Compiler measurements

Apple M1 Max, 10 logical CPUs, macOS ARM64, revision `3d9e3b4c`. Run `make -j6 cfabric lib` then `python3 bench/compiler_jobs.py --reps 9`. Times are wall-clock medians in milliseconds. Each workload used one warm-up per worker count, then nine interleaved rounds. CLI samples include process startup. The separate trace runs checked whether parallel work actually happened. These are synthetic inputs, so use the operating points as leads for real projects.

| Fixed work | 1 | 2 | 4 | 8 | Interpretation |
|---|---:|---:|---:|---:|---|
| 32 independent C strings, 60 functions each, session API | 25.79 | 26.02 | 25.91 | 26.23 | Python thread pool, includes session creation and destruction. The shared workspace serializes compilation. |
| 16 one-function files, in-process link via CLI | 5.55 | 11.19 | 12.00 | 14.01 | Even two workers doubled latency. |
| 32 files × 60 functions | 31.61 | 28.71 | 22.97 | 21.56 | Eight workers yielded 1.47× serial throughput. |
| 32 files, four heavy files at indices 0, 8, 16, 24 | 20.79 | 28.14 | 27.71 | 27.07 | One worker received every heavy file. |
| Same distribution, heavy files at indices 0–3 | 21.56 | 23.90 | 21.53 | 20.84 | Spreading work cut eight-worker latency by 23% versus the skewed order. |
| 16 files × 30 functions, one 300,000-byte global | 11.87 | 19.17 | 19.16 | 19.38 | All worker configurations fell back to serial compilation. |
| One ARM64 object, 3,600 functions | 38.50 | 26.54 | 21.91 | 22.76 | Four workers yielded 1.76×. All parallel objects differed in bytes from serial. |

The two uneven cases use 210 functions per heavy file and 10 per light file. Each generated function runs the same integer loop. The link measurements use `--link --emit-only --jobs=N`. Object builds use `CF_OBJECT_JOBS=N` and `-c`. Outside timed runs, the host compiler linked each object to a reference harness that called every exported function for five inputs. All 18,000 checks per configuration passed. This does not establish equivalence for relocations, debug data or arbitrary programs.

### Multi-file linking after R02

Same host and nine-round protocol as above. The new scheduler distributes
large files first, retains original slot indices, resets only the live
table extents between inputs and leaves unused result pages untouched.
Timings include all these changes.

| 32-file workload | 1 | 2 | 4 | 8 | Previous 8 |
|---|---:|---:|---:|---:|---:|
| Balanced | 32.00 | 28.16 | 21.41 | 20.48 | 21.56 |
| Heavy files at multiples of eight | 21.36 | 22.30 | 19.11 | 18.23 | 27.07 |
| Heavy files at indices 0–3 | 21.34 | 21.82 | 18.49 | 18.06 | 20.84 |

### Session workers after R04

The [optional session pool](compile-parallelism.md#concurrent-c-api-sessions)
was tested with 15 interleaved rounds per configuration, using 32 C inputs
of 60 functions each. Each cell gives median batch time / p95 individual
compile latency (including queueing), in ms. Peak RSS includes the host.

| Loaded compilers | 1 caller | 2 callers | 4 callers | 8 callers | Peak RSS |
|---|---:|---:|---:|---:|---:|
| 1 | 27.33 / 0.95 | 27.61 / 5.23 | 27.62 / 13.47 | 28.00 / 19.16 | 80.7 MiB |
| 4 | 26.68 / 0.92 | 14.26 / 1.00 | 8.13 / 1.17 | 8.33 / 4.87 | 90.5 MiB |

### Generated programs

`python3 bench/benchmark_parallel.py --reps 5` found outlined regions in 5 of 17 kernels. CFabric execution times in this harness use the fastest of three runs. The repetitions argument controls the OpenMP reference. The existing `tests/core/test_parallel.py` suite passed.

| Kernel | Serial ms | Automatic ms | Output |
|---|---:|---:|---|
| Mandelbrot | 1.179 | 0.327 | Match, 3.61× |
| Raytracer | 2.361 | 0.448 | Match, 5.27× |
| Navier–Stokes 2D | 5.536 | 5.598 | Match, roughly even |
| Navier–Stokes 3D | 11.122 | 11.219 | Match, roughly even |
| Floyd–Warshall | 0.449 | 1.095 | **Mismatch. Discard performance comparison.** |

**Original correctness blocker, subsequently fixed in R01.** On the [Floyd–Warshall kernel](../bench/benchmark_vs_clang.py#L723), serial CFabric and host cc -O2 both returned `6115386187498624106` for seed 1. Four runs each of `--parallel`, `--parallel=2`, `--parallel=4` and `--parallel=8` produced 16 different results, all incorrect. The netlist placed the matrix update in an outlined worker. The outer k iterations need earlier matrix updates. Until the compiler can prove the relevant memory accesses independent, keep this workload serial.

### Additional decisions

| ID | Priority | Evidence | Proposed decision and acceptance check | Decision |
|---|---|---|---|---|
| R01 | High | [Capture analysis](../src/frontend/c/c_synth_par.inc#L358) can treat a pointer as read-only while the body writes through aliases. [IR checks](../src/ir/opt.c#L109) do not establish independence across k iterations in the failing case. | Require proof of disjoint writes and absence of cross-iteration read/write dependencies before outlining. Keep uncertain loops serial. Check the full matrix against a scalar oracle across seeds and thread counts while retaining independent reductions. | Verified |
| R02 | Medium | [Worker assignment](../src/link_api.c#L258) previously used file index modulo worker count. Reordering the heavy files alone changed eight-worker time substantially. | Schedule large files first using input size or historical cost. Keep original IDs for layout and import order. Retest both distributions and compare program output, initialization and diagnostics. | Verified on ARM64 |
| R03 | Medium | [Worker creation](../src/link_api.c#L325) gates on file count. 16 tiny files got slower at every parallel setting. | Evaluate an automatic cost threshold that respects explicit job limits. Measure the crossover for cold and warm runs with header-heavy files. | Open |
| R04 | Medium | [Session locking](../src/api.c#L134) protects shared scratch but limits aggregate throughput. | Separate mutable frontend pools, optimizer scratch and emitter state into a bounded pool of worker contexts. Benchmark throughput, p95 wait, RSS and output isolation under 1–8 concurrent callers before removing the lock. | Verified on ARM64 |
| R05 | Medium | [Object pipeline](../src/arch/bitstream_arm64_parallel.inc#L203) has its own worker limit. Eight workers did not improve on four here. | Give file and body scheduling one budget to avoid oversubscription. Test nested hosted builds and report peak concurrent workers, memory and tail latency. | Open |
| R06 | Medium | [Runtime dispatch](../src/runtime.c#L582) uses a process-wide region lock and creates threads on each invocation. Two eligible kernels showed no gain. | Measure dispatch and lock contention separately before considering a reusable pool or a higher work threshold. Require equivalence under nested calls and simultaneous hosts. | Open |
| R07 | Medium | [Library setter](../src/api.c#L428) changes the runtime thread cap. [Frontend eligibility](../src/frontend/c/c_synth_stmt.inc#L1490) reads a separate compiler field. | Distinguish the compile-time permission from the execution budget. Resolve R01 before enabling more transformations. Add a library test checking both emitted regions and results. | Open |
| R08 | Medium | Parallel object bytes differed despite matching scalar results. | Compare sections, symbols and relocations independently, then decide whether reproducible builds require stable ordering across worker counts. Include repeated builds at each count. | Open |

The measured slice overflow also strengthens P05. Record both discarded worker time and serial retry time before considering a layout change. Keep the correctness checks for out-of-range references and ordered imports.

## Decision log

Record why a choice was made, including the cost accepted. Keep prior decisions when superseding them.

| ID | Date | Decision and rationale | Alternatives and tradeoffs | Verification or revisit trigger |
|---|---|---|---|---|
| A01 | 2026-12-21 | Reserve the entire linked code span. A new link retires previous linked pointers. | JIT pointers survive both call types at a cost in slab space. | `f46c96d0` mixed compile/link sequence |
| A02 | 2026-12-21 | Return empty lookups after a failed build of that kind. | Avoid retaining partially built results. Previously saved JIT pointers remain valid. | `68b06a7b` failed compile and second-file failure |
| A03 | 2026-12-21 | Reject duplicate strong definitions after ordered import. Omit compiler initializer cores from exports. | Preserve file-local and tentative declarations. General weak/common resolution is separate. | `6e13e54f`, `4a59c86d` reversed order, two-worker duplicate and parallel suite |
| A04 | 2026-12-21 | Use linked offsets for exported objects, image extent for data views and per-file spans for resets. | File-local names are ambiguous after linking. Reset also refreshes live TLS copies. | `930f91de`, `3d9e3b4c` data, strings, TLS and relink tests |
| A05 | 2026-12-21 | Drop link-only definitions, paths and base directory on all returns. | Explicit buffer growth remains persistent. | `41753c25` success and failure |
| A06 | 2026-12-21 | Reject excess or oversized definitions with a one-based index. | Retain fixed capacity of 64 names with 63-byte names and 127-byte values. | `3862d736` boundary tests |
| A07 | 2026-12-21 | Introduce opaque sessions for C builds and linking. Queue access to shared compiler scratch. | Independent results and host symbols. Legacy calls require external serialization. R04 tracks throughput. | `e0a4de2a` threaded submissions and interleaved links |
| A08 | 2026-12-21 | Retire all images together on explicit session destruction. | Host must quiesce all users first. Shared compiler pools retain high-water capacity. | `dc605809` 64 create/build/destroy cycles with another live session |
| A09 | 2026-12-21 | Deliver synchronous build errors with stage, file and line when known. | Borrowed callback data, no compiler reentry. Keep the legacy error string. | `3bf4c2a0` parser, unresolved external and per-session callbacks |
| R01 | 2026-12-21 | Keep unproven pointer dependencies serial before outlining. | The original raytracer and fluid benchmark loops also lose eligibility. Extend to affine rows only with bounds and alias proofs. | 12 full matrix comparisons against a Python oracle, alias tests and all 17 benchmark outputs matched. Mandelbrot retained parallel reduction. |
| R04 | 2026-12-21 | Bound active compiler workspaces using independently loaded copies of the same library. Pin sessions to the least populated worker at creation. | Optional registration preserves single-library deployment. Workers stay resident. The p95 metric includes compilation and wait together. | Four callbacks reached a rendezvous under separate compiler locks. Four callers completed the fixed batch 3.40× faster with four workspaces. |
| R02 | 2026-12-21 | Assign large files first by estimated bytes. Resolve cross-file references in input order in the parent. | File length misses transitive header costs. Per-file symbol tables can produce extra relocations. | Both heavy-file orders use four distinct workers. Long-name, initialization, duplicate diagnostic, TLS and fallback checks passed. Eight-worker skewed latency fell 32.7%. |

## R01b results

Decisions recorded 2026-12-21 for automatic threading in the C frontend.
The [design notes](parallelism.md) explain the acceptance rules and limits.

| Item | Commit | Decision | Verification |
|---|---|---|---|
| R01b.1 | `8aeb18de` | Classify memory effects and widths in the IR. | Opcode fixtures and 16-byte node assertion |
| R01b.2 | `54e5eb1a` | Track affine byte intervals in scoped side tables. | Unit tests for strides, bounds, overflow and narrowing |
| R01b.3 | `66215f57` | Require disjoint iteration windows for writes. Replay lowering on failure. | RGB and row outputs, recurrences, nonlinear indices and multiple bases |
| R01b.4 | `a82c6f1c` | Summarize recursive helpers and check pointer arguments at every call. | Raytracer checksum at 1, 2, 4 and 8 threads, hidden writes and aliases |
| R01b.5 | `c52f5f63` | Estimate dispatch work independently of the loop counter. | Flat sums at 256 and 1,048,576 trips |
| R01b.6 | `112f4a09` | Report final C loop decisions with `--explain-parallel`. | Rejection after replay, accepted span and stride, unchanged stdout |
| Follow-up | `b30d40bc` | Keep pre-existing induction variables serial because workers do not update the caller's counter. | A previously incorrect result of 0 now matches 2000. A mixed pair retains the proven site. |

### Paired measurements

Apple M1 Max, 10 logical CPUs, native ARM64 JIT. Run
`python3 bench/benchmark_parallel.py --cf-runs 11 --reps 5 --json /tmp/parallel.json`.
Each kernel ran in 11 pairs of fresh processes, alternating order. The table
uses JSON medians from `--stats`. The console displays minimum execution
times. All 374 timed outputs matched their respective serial reference.
The benchmark now checks process status and nonempty output on every sample
(`180a4526`). The independent Floyd–Warshall gate checks all matrix entries
against a Python oracle for three seeds and four thread counts.

| Kernel | Compile serial µs | Compile parallel µs | Run serial ms | Run parallel ms | Outcome |
|---|---:|---:|---:|---:|---|
| Raytracer 320×200 | 966.1 | 1038.6 | 2.473 | 0.577 | 4.29× |
| Mandelbrot 240×160 | 422.0 | 507.2 | 1.209 | 0.270 | 4.48× |
| Floyd–Warshall 160 | 496.0 | 504.5 | 0.468 | 0.465 | Serial |
| Navier–Stokes 64×64 | 1409.5 | 1386.6 | 5.843 | 5.779 | Serial |
| Navier–Stokes 24³ | 1339.1 | 1430.2 | 11.649 | 11.676 | Serial |

Two of 17 kernels qualify, up from one after R01. The earlier conservative
raytracer baseline with `--parallel` took 2.435 ms. Treat small changes in
serial workloads as noise. Both fluid kernels still need stronger alias
analysis. Rejected speculative regions can cost an extra lowering pass.

The flat-loop calibration used 20 calls with bounds from N+1 to N+20,
accumulating `(i*31)&255` through a local temporary. Across seven runs at
N=256, median total time with threading enabled fell from 2.260 ms to
0.007 ms after scaling the work estimate. At N=131,072 the inline outlined
loop still took 1.671 ms versus 1.205 ms serial. At N=524,288 threaded
execution took 3.098 ms versus 4.892 ms serial. Recheck the threshold on
other hosts and after any runtime worker pool change.

## Multi-array alias analysis

The C frontend now checks each captured array independently and checks
separation between arrays whenever at least one is written. The
[design notes](parallelism.md) describe the source-order fallback.

| Decision | Commit | Evidence |
|---|---|---|
| Track access windows per capture and recognize independent heap allocations | `3a1b6e97` | Two outputs from malloc and calloc pass the static check. |
| Guard unresolved pairs in 64-bit callers and use one chunk on overlap | `b7d90ecf` | An instrumented ARM64 object requested the expected chunk counts on nine calls. Negative strides, identical pointers, both overlap directions, adjacent buffers, empty input, reductions and shared inputs passed. |
| Compare the same numerical loop on adjacent and overlapping views | `7ed18282` | Both checksums matched an independent host cc -O2 build. |

Run `python3 bench/benchmark_parallel.py --cf-runs 11 --include-alias --json /tmp/alias.json`.
These are paired medians on an Apple M1 Max with 10 logical CPUs. The two
new cases use 16,384 doubles and 72 arithmetic iterations per element.
The overlapping case shifts the destination forward by one element so
that every iteration after the first reads the preceding result.

| Workload | Serial compile µs | Parallel compile µs | Serial run ms | Parallel run ms | Outcome |
|---|---:|---:|---:|---:|---|
| Adjacent buffers | 393.1 | 464.6 | 1.943 | 0.438 | 4.44× |
| Overlapping buffers | 382.0 | 476.5 | 4.286 | 4.269 | Source-order fallback |
| Raytracer | 958.9 | 1051.2 | 2.403 | 0.467 | 5.15× |
| Mandelbrot | 406.8 | 455.5 | 1.206 | 0.295 | 4.09× |
| Floyd–Warshall | 441.2 | 465.3 | 0.453 | 0.465 | Serial |

All 418 timed executions matched the respective serial output. Four of
19 kernels have outlined loops, including the forced overlap case. Two
of the original 17 qualify, unchanged. Both fluid kernels still contain
unsupported inclusive loop bounds, and their solvers also have true
dependencies or data-dependent indices. Runtime checks add up to one
comparison of intervals per pair involving a write. Conservative intervals
can serialize views that only overlap in unused gaps.

## Loop canonicalization and array analysis

Reviewed at `3bb9be60` on macOS ARM64. These are proposed decisions for
generated C programs. The earlier [multi-array results](#multi-array-alias-analysis)
remain the performance baseline. The [compiler and runtime register](#additional-decisions)
tracks scheduling, worker reuse, API controls and reproducibility separately.

### Evidence that affects priority

**L01 reproduces a compilation failure.** Save this as `capture.c` and compare
`./cfabric capture.c` with `./cfabric --explain-parallel capture.c`.

```c
void f(double *d, double *u, double scale, int n) {
    for (int i = 0; i < n; i++) {
        double v = scale * u[i];
        d[i] = v;
    }
}
int main(void) { return 0; }
```

Serial compilation succeeded. Parallel compilation exited 1 with
`undeclared identifier 'u'`. Both `u[i] * scale` and `scale * (u[i])`
compiled with a runtime alias check. The [declaration scan](../src/frontend/c/c_synth_par.inc#L130)
treats any identifier as a possible type followed by stars and a name.
That can misclassify multiplication as a pointer declaration. Verify the
root cause with a regression test before replacing the scan.

**Loop form is only the first filter.** In temporary copies of the benchmark
sources, the original 2D and 3D fluid kernels reported 9 and 18 unsupported
loop forms respectively. Changing only the [2D advection outer test](../bench/benchmark_vs_clang.py#L843)
from `j <= NS_N` to `j < 65` preserved serial output `203220` and reproduced
L01 under parallel compilation. Replacing the 3D `<= NS3_N` bounds with
`< 25` preserved output `84966`. All 18 previously unsupported sites then
reported too little work. Neither experiment establishes a speedup.

### Proposed decisions

| ID | Priority | Finding | Proposed decision | Evidence required to close | Status |
|---|---|---|---|---|---|
| L01 | High | A valid multiplication can lose a captured pointer. | Resolve declarations using actual types and lexical scope. Decline uncertain outlines before lowering. | Compile and execute all three spellings above, typedefs and shadowed names. Retest modified 2D advection. | Open |
| L02 | Medium | [Counted loop detection](../src/frontend/c/c_synth_stmt.inc#L674) and specialized paths use overlapping rules. | Share one description of the counter, bounds, step, signedness and exit condition. Keep each transformation's eligibility separate. | Compare recognized loops, generated code and compile time across scalar, SIMD, unrolled and threaded paths. | Open |
| L03 | Medium | Inclusive bounds miss the threading path. | Represent inclusive endpoints directly or widen arithmetic before computing trip counts. | Test empty and singleton ranges, non-unit steps and extreme bounds without overflowing. Recheck both fluid kernels. | Open |
| L04 | Medium | Threading requires a known start and positive constant step. | Support invariant starts, descending loops and alternative increments in stages. Require a termination proof for unequal endpoints. | Exercise zero trips, uneven tails, reversed comparisons, mutated bounds and unreachable endpoints. | Open |
| L05 | Medium | [Affine evaluation](../src/ir/affine.h#L44) relies on scoped facts and a limited expression set. | Propagate derived counters and row offsets through proven definitions. Invalidate facts on writes, escapes and uncertain joins. | Compare direct expressions with temporaries and running offsets. Reject branch-dependent or wrapping updates. | Open |
| L06 | Medium | Derived pointers can obscure the original array. | Normalize subscripts and pointer arithmetic to a base plus byte offset. Retain width and allocation identity. | Require equivalent results for row pointers, flattened indexing, casts, negative strides and partially overlapping views. | Open |
| L07 | Medium | [Runtime checks](../src/frontend/c/c_synth_par.inc#L526) include unused gaps and the base address. | Measure false overlap first. Tighten endpoints for nonzero starts before considering strided sets. | Record actual chunk counts for interleaved views, adjacent intervals, one-byte overlaps and address wrap. | Open |
| L08 | Medium | Bounded data-dependent reads in advection fall outside the affine proof. | Consider conservative read ranges from proven clamps. Preserve source order for in-place solver dependencies. | Compare complete fields against serial results across seeds, boundary cells, aliases and worker counts. Keep Floyd–Warshall as a negative control. | Open |
| L09 | Medium | [Dispatch cost](../src/frontend/c/c_synth_par.inc#L559) discounts flat loops and treats nested loops uniformly. | Estimate total work across the nest. Evaluate row grouping or flattening only for independent iterations. | Measure 24³ and 64² cases including startup, guard cost and short-loop regressions. Coordinate with R06. | Open |
| L10 | Medium | [Guard insertion](../src/frontend/c/c_synth.c#L3010) can repeat lowering for the whole unit. | Attribute time to replay before choosing local re-lowering or delayed guard emission. | Compare units with zero, one and many guards, mixed rejections, peak nodes and diagnostics. | Open |
| L11 | Medium | Runtime interval checks currently require 64-bit pointers. | Keep other widths serial pending a target-specific arithmetic proof and a supported threaded runtime. | Verify native and cross-target behavior, address wrap and safe fallback before enabling another target. | Open |
| L12 | Low | An outlined loop may execute one chunk. The compiler report cannot identify the runtime path. | Add opt-in counts for guards, overlaps, chunks and workers if the dispatcher test proves insufficient. | Separate eligibility from actual concurrency. Check output stability and overhead with reporting disabled. | Open |

Start with L01. Review L02 and L03 together once the reproducer passes.
L05 and L06 provide the facts needed for L07 and L08. L09 and L10 can
be measured independently. For each accepted or deferred proposal, add its
date, rationale, tradeoff and verification or revisit condition to the
[decision log](#decision-log). Keep the original benchmark set separate
from additional probes so coverage remains comparable.
