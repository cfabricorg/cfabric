# Frontend Debugging Cookbook

Practical recipes for using the shared frontend check, diagnostic, recovery,
filtering, and resolution-trace helpers. For the architecture and API contract,
see [`frontend-development.md`](frontend-development.md).

The helpers are opt-in and do not change the normal compile path unless one of
their development options is passed.

## Quick start

Build the normal development binaries:

```sh
make -j16 cfabric cfpkg
```

For a Rust source file, start with a semantic-only check:

```sh
./cfabric --check-only --stop-after=check --diag-format=jsonl file.rs
```

When checking a cfpkg project:

```sh
cfpkg check --diag-format=jsonl --stop-after=check
```

Use this progression when a failure is unclear:

1. Get the exact diagnostic with JSONL (`--diag-format=jsonl`).
2. Narrow work with `--filter-unit`, `--filter-file`, or `--filter-symbol`.
3. If one item fails early and hides others, use `--recover-check --max-errors=N`.
4. For method/function/field/generic failures, add `--trace-resolution`.
5. Use `--trace-unit` / `--probe-unit` / `--probe-file` for stage and item flow.
6. Reproduce with `--stop-after=parse`, `resolve`, `check`, `lower`, or
   `codegen` to locate the failing phase.

## Where output goes

- Diagnostics and trace/probe lines are written to **stderr**.
- JSONL mode writes one diagnostic JSON object per line. Trace/probe/resolve
  lines keep the human `cfabric:` prefix and are not JSON.
- Trace/probe and resolution tracing are silent unless explicitly enabled.
- Exit status is nonzero when a fatal error or recovered semantic error remains.

## General frontend loop tool (Rust, C, C++, Swift, C#, ...)

`tools/frontend_loop.py` wraps the shared stage/filter/JSONL contract so the
same diagnose/reproduce/fixture loop works for any frontend:

```sh
# Batch check diagnostics, group unique signatures, save artifacts
python3 tools/frontend_loop.py diagnose --project-dir /path/to/project \
  --lang rust --stage check --recover-check --max-errors=20

# Print the exact focused cfabric command for one crate/unit
python3 tools/frontend_loop.py repro --project-dir /path/to/project \
  --unit regex_automata --mode compile

# Run a focused object compile and parse/save its diagnostics
python3 tools/frontend_loop.py compile --project-dir /path/to/project \
  --unit regex_automata

# Run reusable fixtures (check, lower, or run mode)
python3 tools/frontend_loop.py fixture run tests/frontends/fixtures/rust tests/frontends/fixtures/c

# Line-based delta reduction preserving one diagnostic signature
python3 tools/frontend_loop.py reduce failing.rs --lang rust --mode check \
  --signature "mismatched types: expected i32" --time-budget 30
```

Behavior:

- `diagnose` uses the requested shared stage (`--stage check|lower|...`),
  forwards filters/recovery/JSONL options, groups diagnostics by language,
  phase, unit, symbol, path, and normalized message, and prints source
  excerpts. Artifacts (`command.txt`, `output.log`, `diagnostics.jsonl`) are
  written under `--artifacts-dir` or `target/frontend-loop/<timestamp>-...`.
- For Rust projects with a crate graph (`target/cfg/rust-crates.txt` by
  default), `--unit <crate>` selects that crate's source and writes a focused
  closure-only graph to `target/frontend-loop/graphs/<crate>.graph` (root and
  lower target set to that crate, plus only its transitive dependencies).
  `repro --mode compile` then emits a single-crate
  `cfabric --crate-graph <focused> ... -c -o ...` command, so unrelated crates
  in a large workspace graph are neither parsed nor analyzed. For other
  frontends pass the source file directly; the same stages and filters apply.
- Focused `diagnose`/`compile`/`repro --run` runs persist their result under
  `target/frontend-loop/cache/<key>` (normalized command, cfabric executable
  bytes, focused graph, crate `.rs` trees, and relevant environment). Successful
  compiles store and copy back the object plus `.cfrmeta`; failures store and
  replay diagnostics. Use `--no-cache` or `FRONTEND_LOOP_NO_CACHE=1` to bypass
  the result cache, and `--no-context` only changes presentation, not the key.
- `compile` runs that focused command with `CFPKG_TRACE_COMMANDS` context and
  saves the exact command, output, and JSONL diagnostics.
- `fixture run` discovers `.toml` fixture descriptors (see below), supports
  `check`/`lower`/`compile` and `run` modes, and works across frontends.
- `reduce` repeatedly removes line chunks while the selected command still
  fails with the required `--signature` substring, bounded by
  `--time-budget`.
- `repro`/`compile` require an explicit source for non-Rust frontends when no
  Rust crate graph is present.

### Fixture format

```toml
name = "rust-lower-context"
language = "rust"
mode = "lower"          # check | lower | compile | run
source = "main.rs"
expect_exit = 1
jsonl = true
recover_check = false   # optional
max_errors = 2          # optional
[expect]
jsonl_contains = [
  {phase = "lower", symbol_contains = "wrong_array", path_contains = "b.rs",
   message_contains = "incompatible aggregate types"},
]
```

Supported expectations:

- `expect_exit` — process exit (for `run`, the executed binary's exit)
- `expect_build_exit` — expected build exit for `run` fixtures
- `expect.contains` / `expect.not_contains` — combined output substrings
- `expect.stdout_contains` — stdout substrings (run mode)
- `expect.jsonl_contains` — partial JSONL record matches; fields ending in
  `_contains` perform substring matching (for example `path_contains`,
  `symbol_contains`, `message_contains`)

### Reproducing cfpkg build commands

Set `CFPKG_TRACE_COMMANDS=1` to print every process command cfpkg spawns.
Even without it, a failing process prints the exact failing command (for
example the per-crate `cfabric ... -c -o <object> ...` invocation), so a build
failure can be rerun directly without replaying the whole package build.

## Rust: fast iteration

### 1. Check one package/root without codegen

```sh
./cfabric --check-only --stop-after=check --diag-format=jsonl crates/core/main.rs
```

Rust `--check-only` runs parse, mono/resolution, type checking, borrow checking,
and folding, then stops before lowering and codegen.

Check only a parse boundary:

```sh
./cfabric --stop-after=parse --diag-format=jsonl crates/core/main.rs
```

Check through lowering but not backend codegen:

```sh
./cfabric --stop-after=lower --diag-format=jsonl file.rs
```

### 2. Narrow to a crate, file, or symbol

```sh
./cfabric --check-only --diag-format=jsonl \
  --filter-file=sync/list.rs --filter-symbol=insert crates/core/main.rs
```

- `--filter-file` matches source paths.
- `--filter-unit` matches crate/unit names (or path for C/C++ TUs).
- `--filter-symbol` matches top-level function/constant/type/impl symbols.
- Matching roots still pull in lazily checked callees and closures for later
  borrow/fold passes. Parsing/module loading still walks the input graph.
- Filtered runs are development runs: cfpkg does not reuse/write normal check
  cache state for them.

Use `cfpkg` equivalents when working inside a manifest:

```sh
cfpkg check --unit app --file src/main.rs --symbol main \
  --stop-after=check --diag-format=jsonl
```

### 2b. Probe one Rust specialization without rebuilding the whole graph

For cross-crate generic failures, seed the Rust frontend with an explicit probe
root instead of compiling or lowering the whole graph:

```sh
./cfabric --virtual-check --diag-format=jsonl --timing \
  --probe 'to_value::<&str>' --crate-graph target/cfg/rust-crates.txt \
  crates/core/main.rs
```

Virtual check runs the normal parse → monomorphize → check/borrow/fold →
lowering-validation pipeline, but only instantiates/checks/lowers functions
reachable from the probes and discards emitted netlist nodes per function before
codegen. By default (`--virtual-deps=auto`) it also prunes dependency crates to
those whose source declares the probe target plus their dependency closure;
`--virtual-deps=full` disables pruning. Diagnostics include `provenance` frames
(probe root and instantiation chain) in JSONL.

Probe forms:

- `name` / `name::<T>` / `fn:name::<T>` for concrete or generic functions;
  qualified forms such as `serde_json::to_value::<&str>` disambiguate by crate
  or source-path qualifier.
- `Type::method`, `Type<Arg>::method`, `Type<Arg>::method::<U>`, and
  `&Type::method` for inherent/trait methods.
- Qualified type arguments such as `serde_json::to_value::<&grep_printer::Stats>`
  disambiguate duplicate type names; `--virtual-deps=auto` includes crates that
  declare those referenced types.
- `sym:<mangled-name>` or `sym_prefix:<prefix>` roots an exact or checker/mono
  generated specialization (including deferred `__gi_...` copies); a trailing
  `*` is accepted as a prefix hint.

Use the workflow wrapper for summaries, slowness timing, and automatic repro
output:

```sh
tools/rust_virtual_check.py \
  --source crates/core/main.rs \
  --crate-graph target/cfg/rust-crates.txt \
  --probe 'to_value::<&str>' --timing \
  --emit-fixture /tmp/vrepro
```

`--emit-fixture DIR` delta-reduces single-file probes into a ready `.rs`/`.toml`
regression fixture, or writes an exact JSON repro record + replay script for
cross-crate probes. See [`rust-virtual-check.md`](rust-virtual-check.md) for
probe syntax details, dependency-pruning behavior, JSONL provenance, examples,
and current limitations.

### 3. Collect multiple independent errors

```sh
./cfabric --check-only --recover-check --max-errors=5 \
  --diag-format=jsonl file.rs
```

```sh
cfpkg check --recover-check --max-errors=5 --diag-format=jsonl
```

- Default behavior without `--recover-check` remains abort-on-first-error.
- `--recover-check` without an explicit budget defaults to 20 diagnostics.
- Recovery boundaries exist for Rust top-level functions, constants, trait
  definitions (supertrait validation), and trait-impl validation.
- Parser/module-loading/macro-expansion errors remain fatal.
- Failed items are marked so direct/transitive call-chain dependencies do not
  flood follow-on errors. Type/field/trait-resolution cascades can still need
  additional suppression.
- A recovered run still exits nonzero if any semantic error was emitted.

### 4. Inspect macro-expanded diagnostics

Rust macro expansion registers expanded-to-original line maps. When a
diagnostic originates in macro-generated text, JSONL reports the original
invocation line, the first non-whitespace token column on that line, and:

```json
{"note":"in macro expansion", "...":"..."}
```

Example diagnostic shape:

```json
{"severity":"error","language":"rust","phase":"check","unit":"main","symbol":"main","path":"/tmp/macro_map.rs","line":12,"column":5,"message":"mismatched types: expected i32, found bool","note":"in macro expansion"}
```

Human output preserves the original source excerpt and prints:

```text
cfabric: /tmp/macro_map.rs:12: rust: mismatched types: expected i32, found bool
        outer!();
  note: in macro expansion
```

Current limitation: mapping is line-based; exact token/column mapping inside the
macro body and full definition-site origin chains are future work.

## Rust: resolution tracing

Enable focused resolution events:

```sh
./cfabric --check-only --trace-resolution file.rs
```

Narrow output with a case-sensitive substring match on symbol, receiver, or
detail:

```sh
CF_TRACE_RESOLUTION_MATCH=Atomic ./cfabric --check-only --trace-resolution \
  --filter-file=sync/list.rs --filter-symbol=insert crates/core/main.rs
```

You can also use `CF_TRACE_RESOLUTION=1` instead of `--trace-resolution`.
`--trace-resolution` is forwarded by `cfpkg check --trace-resolution`.

### Trace event shape

```text
cfabric: resolve lang=rust kind=<kind> phase=<phase> symbol=<name> receiver=<type> decision=<decision> detail=<...>
```

`kind` is one of:

- `method` — method lookup/dispatch
- `function` — direct function calls
- `assoc-fn` — `Type::function` associated calls
- `generic-impl` — generic impl activation/instantiation decisions
- `field` — field access and autoderef resolution (checker and lowering)

### Reading `field` traces

A field lookup prints:

- `decision=start` with the original receiver
- `decision=missing-field detail=struct_id=...` when the field is absent
- `decision=unwrap-smartptr detail=inner=...` for `Arc`/`Box`/`Rc`
- `decision=unwrap-wrapper detail=field=value inner=...` for transparent
  wrappers such as `CachePadded.value`
- `decision=unwrap-guard detail=inner=...` for guard wrappers
- `decision=deref-candidate-found` / `deref-candidate-miss` for
  `Deref`/`DerefMut` lookup
- `decision=deref-resolved detail=method=... inner=... field_index=...`
- `decision=success detail=struct_id=... field_index=...`
- `decision=failure detail=... reason=...`

Checker events use `phase=lookup`; lowerer events use `phase=lower`. Filtering
and running `--stop-after=lower` verifies that checker and lowering agree.

Example chain:

```text
cfabric: resolve lang=rust kind=field phase=lookup symbol=back receiver=Arc___rs_m504__CachePadded___rs_m481__Inner___rs_m480__Message decision=start
cfabric: resolve lang=rust kind=field phase=lookup symbol=back receiver=Arc___rs_m504__CachePadded___rs_m481__Inner___rs_m480__Message decision=missing-field detail=struct_id=2157
cfabric: resolve lang=rust kind=field phase=lookup symbol=back receiver=Arc___rs_m504__CachePadded___rs_m481__Inner___rs_m480__Message decision=unwrap-smartptr detail=inner=_rs_m504__CachePadded___rs_m481__Inner___rs_m480__Message
cfabric: resolve lang=rust kind=field phase=lookup symbol=back receiver=_rs_m504__CachePadded___rs_m481__Inner___rs_m480__Message decision=unwrap-wrapper detail=field=value inner=_rs_m481__Inner___rs_m480__Message
cfabric: resolve lang=rust kind=field phase=lookup symbol=back receiver=_rs_m481__Inner___rs_m480__Message decision=found detail=field_index=1
cfabric: resolve lang=rust kind=field phase=lookup symbol=back receiver=_rs_m481__Inner___rs_m480__Message decision=success detail=struct_id=2151 field_index=1
```

Receiver names include Rust frontend mangling (`_rs_m<N>__...` and generic
suffixes). Match a stable fragment with `CF_TRACE_RESOLUTION_MATCH`.

### Reading `generic-impl` traces

`generic-impl` events show why a generic impl block was or was not instantiated:

```text
cfabric: resolve lang=rust kind=generic-impl phase=activate
  symbol=_rs_m485__Atomic___rs_m492__Entry receiver=_rs_m485__Atomic
  decision=skip detail=trait=Send bounds=T:Pointable target_args=1 args=1 candidates=2 reason=already instantiated
```

Fields in `detail`:

- `trait=...` or `trait=inherent`
- `bounds=T:Pointable,...` — declared template bounds
- `failed_bound=... failed_param=N` — the bound that rejected the candidate
- `target_args=N args=N` — expected and supplied template argument counts
- `candidates=N` — number of generic impl templates for this target
- `reason=accepted|already instantiated|target pattern mismatch|unsatisfied bound|unresolved argument|argument disallowed`

This is the preferred first tool when a method is unexpectedly missing or falls
back to a builtin. Avoid adding temporary `getenv`/`fprintf` diagnostics.

### Reading method/function/assoc traces

- `kind=method phase=lookup ... decision=start`
- `kind=method phase=dispatch ... decision=found detail=<fn-name>`
- `decision=found-failed` — resolved to a function previously marked failed by
  recovery
- `decision=builtin-atomic detail=scalar-receiver|pointer-pointee` — a builtin
  atomic fallback intercepted the method
- `decision=ptr-builtin-fallback` — no receiver method was found and a pointer
  builtin fallback is being used
- `kind=function phase=call ... decision=found|miss|builtin-drop`
- `kind=assoc-fn phase=lookup ... decision=found|arity-match`

If a method resolves incorrectly, compare `receiver=...`, the `generic-impl`
activation lines for that receiver, and the final `method dispatch` decision.

## Rust: trace/probe flow

Stage-level tracing:

```sh
./cfabric --check-only --trace-unit=app --probe-unit=app file.rs
./cfabric --check-only --trace-unit=src/list.rs --probe-file=src/list.rs file.rs
```

Per-item events are emitted when the filter matches:

- `check-fn-start` / `check-fn-done` / `check-fn-failed`
- `check-const-start` / `check-const-done` / `check-const-failed`
- `probe stage=check-item` with the symbol name

`trace` and `probe` are intentionally cheap stage/item breadcrumbs. Use
`--trace-resolution` for lookup decisions.

Legacy `CF_RUST_TRACE=1` remains supported for parser/mono trace debugging.

## C and C++ workflows

Skip nonmatching translation units before analysis:

```sh
./cfabric --check-only --lang=c --filter-file=src/main.c src/main.c
./cfabric --check-only --lang=cpp --filter-file=src/main.cpp src/main.cpp
```

If the file does not match the filter, `cfabric` returns successfully without
parsing/checking that TU.

Trace/probe TUs:

```sh
./cfabric --check-only --lang=cpp --trace-unit=main.cpp \
  --probe-file=main.cpp src/main.cpp
```

Current limitations:

- C `--check-only` runs the C analysis path (no backend codegen); diagnostics
  currently have line but usually not column metadata on the legacy path.
- C++ `--stop-after=parse` is a true parser boundary. C++ `check`/`lower` still
  perform semantic validation while lowering and stop before backend codegen;
  the semantic/lowering split remains future work.

## cfpkg workflows

```sh
cfpkg check --diag-format=jsonl --stop-after=check
cfpkg check --unit app --symbol foo --diag-format=jsonl
cfpkg check --recover-check --max-errors=5 --diag-format=jsonl
cfpkg check --trace-resolution --no-cache
cfpkg check --trace-unit app --probe-unit app --stop-after=check
```

- Any development check option disables normal check-cache reuse and cache
  writes for that run.
- Use `--no-cache` when you want to force a completely fresh run.
- `--max-errors=1` is forwarded explicitly; `--recover-check` without
  `--max-errors` uses cfabric's recovery default of 20.

## Benchmarks

Compare staged checks for one or more files:

```sh
python3 tools/bench_frontend_check.py
python3 tools/bench_frontend_check.py --repeat 5 --filter-symbol main file.rs
python3 tools/bench_frontend_check.py --json file.cpp
```

With no file arguments it generates a synthetic Rust fixture and measures
`parse`, `check`, `check+filter:<symbol>`, and `lower`. Use it for relative
comparisons; record timings on the target host rather than treating the sample
numbers in `frontend-development.md` as absolute.

For multi-crate cold-build comparisons against `cargo` / `rustc`:

```sh
python3 bench/bench_rust_workspace.py --phases
python3 bench/bench_rust_workspace.py --crates 32 --fns-per-crate 400 --phases
```

Pass `CF_RUST_PARSE_TIMING=1` alongside `cfabric --timing` to break `parse`
down into `mg_build_graph`, `mg_resolve_imports`, `predeclare_all`, and
`parse_module_tree`.

## Workflow for fixing a Rust frontend failure

1. **Reproduce with the smallest useful scope**
   - Start with `python3 tools/frontend_loop.py diagnose ...` or direct
     `cfabric --check-only --stop-after=check --diag-format=jsonl`.
   - Narrow with `--filter-file` / `--filter-symbol` / `--filter-unit`.
   - Add `--recover-check --max-errors=3` if you need independent failures.

2. **Classify the failure**
   - Parse/macro error: check `--stop-after=parse` and macro note/source mapping.
   - Missing type/method/field: run `--trace-resolution` with a filter such as
     `CF_TRACE_RESOLUTION_MATCH=MyType`.
   - Wrong phase: stop at `resolve`, `check`, then `lower`.
   - Recovery/noise issue: check item trace (`check-fn-failed`,
     `check-const-failed`) and cascade behavior.

3. **Reduce to a minimal fixture**
   - Create a small standalone `.rs` file (or small C/C++ file).
   - Keep only the failing method/field/generic/trait interaction.
   - Verify it fails with the same trace decision before fixing.

   - Save the reduced case as a fixture under `tests/frontends/fixtures/<language>/`
     and run `tools/frontend_loop.py fixture run ...` after the fix.

4. **Fix the generic frontend path**
   - Avoid crate/ripgrep-specific special cases.
   - Prefer generic type/method/field/trait/builtin handling and activate
     existing generic machinery where possible.
   - Keep temporary debug output out of the final patch: use
     `cf_driver_trace_resolution()` or remove it.

5. **Add coverage**
   - Add a fixture/assertion to `tests/cfpkg/test_cfpkg.py` or the relevant
     frontend suite.
   - For helper changes, assert JSONL fields, trace decisions, source mapping,
     recovery behavior, or filter behavior.

6. **Verify no normal-path regression**
   - Run `make -j16 cfabric cfpkg`.
   - Run `test_frontend_check_driver_options` and
     `test_frontend_helper_recovery_filtering_source_trace`.
   - Run `tools/bench_frontend_check.py` for a quick relative timing check.
   - Confirm the trace/dev options are off by default and normal compilation
     behavior is unchanged.


### Partition netlist diagnostics

Rust partitions are balanced deterministically using a per-function AST/cost
model that includes call-heavy constructs, module-wide `JoinHandle::join()`
replay dispatch, and structural drop-cleanup obligations (including repeated
cleanup paths from explicit returns). The model is used only when
`--rust-part=k/N` is active and does not affect single-object compilation.

To inspect a sweep or diagnose a per-object node-limit failure, use:

```sh
tools/rust_partition_stats.py \
  --crate-graph target/cfg/objects/host/dev/rg.graph \
  --source crates/core/main.rs --parts 16 --jobs 8 --top 8
```

The wrapper sets `CF_RUST_PART_STATS=1` and summarizes each partition's:
- planned estimated load
- actual IR node total
- largest functions (`actual nodes/estimated weight`)

The compiler emits opt-in stderr records when `CF_RUST_PART_STATS=1` is set:
`rust-part-plan`, `rust-part-plan-total`, `rust-part-lower`, and
`rust-part-total`. These files can be parsed by other scripts; normal builds
emit nothing and skip all formatting overhead.

### The 64K netlist node limit

Netlist wires are `uint16_t` with `WIRE_NONE = 0xFFFF`, so one global node
table holds at most 65534 nodes (`MAX_NODES` in `src/ir/cfabric_ir.h`). Rust
lowering compacts each function right after lowering it
(`compact_core` in `src/frontend/rust/lower.c`), but every function's nodes
stay resident until whole-program codegen, so the limit that bites on large
crates is *cumulative*, not per-function. Two mechanisms deal with it:

- **Partitions** (`--rust-part=k/N`, driven by cfpkg): each object lowers only
  its function subset. Cross-partition calls become externals
  (`extern_fn_id`), and the test harness `main` is emitted only in part 0.
  This repeats parse/check per part unless the fork-after-check batch mode
  (`--rust-part-out`) is used, so prefer it as a fallback.
- **Native batches** (`cf_native_batch_save` / `cf_native_batches_emit` in
  `src/ir/native_batches.inc`, already used by the TypeScript and Swift
  frontends): after lowering a batch of functions, the node table is copied
  out and `node_count` resets to 0, giving the next batch a fresh 0-based
  wire namespace while externs, constants, and literals stay global. On
  x86-64 (when no `OP_LABEL_ADDR` or inline-asm sections are present),
  `g_cf.label_count` also resets per batch (flushing on label pressure at
  `STATIC_LABELS / 2`) and intra-core `XFIX_LBL_REL32` fixups resolve
  immediately in `cf_x64_emit_batch`, making both wire and label usage
  O(batch) rather than O(crate) in a single parse/check/lower pass.

When a build dies with `netlist node limit exceeded in '<fn>'`, check whether
the named function alone is huge (`CF_RUST_PART_STATS=1` prints per-function
node counts) or whether the crate simply accumulates too many functions —
the fix differs (split/outline one function vs. batching/partitioning).

## For frontend/tool authors

Use the shared layers instead of adding frontend-specific plumbing:

| Need | Shared API / file |
| :--- | :--- |
| CLI options/stages/filters/trace/probe | `src/frontend/driver.h` / `driver.c` |
| Structured diagnostics + JSONL | `src/frontend/diag.h` / `diag.c` |
| Source map registration | `cf_diag_register_source_map()` |
| Save/restore source context | `cf_diag_source_get()` / `cf_diag_source_restore()` |
| Recovery frame | `CfRecoveryFrame`, `cf_recovery_begin/end/try_error()` |
| Resolution tracing | `cf_driver_trace_resolution_enabled()` / `cf_driver_trace_resolution()` |
| Scoped diagnostic attribution | `CfDiagScope`, `cf_diag_scope_enter/leave()` in `src/frontend/diag.h` |
| Shared frontend loop script | `tools/frontend_loop.py` (diagnose/repro/compile/fixture/reduce) |
| cfpkg check flag forwarding | `cfpkg_append_check_flags()` in `tools/cfpkg/provider.c` |
| cfpkg command tracing | `CFPKG_TRACE_COMMANDS=1` in `tools/cfpkg/util.c` |

When adding trace points, pass stable NUL-terminated copies of sliced names
(Rust token slices are often not NUL-terminated). Gate noisy per-node trace
points on a helper check when possible to keep normal compilation fast.

## Helper pitfalls and limitations

- `CF_TRACE_RESOLUTION_MATCH` is a case-sensitive substring match against
  symbol, receiver, or detail. Without it, all resolution events are printed.
- Trace/probe/resolution lines are not JSONL; parse only lines beginning with
  `{` when consuming `--diag-format=jsonl`.
- Macro diagnostics map to original invocation lines and first-token column but
  do not yet carry full macro-definition origin chains.
- Filtered checks are development checks, not a replacement for a full clean
  check when areas outside the selected roots are under investigation.
- Recovery only runs in the Rust semantic checker; parser/module errors remain
  fatal and C/C++/C# do not yet install recovery frames.
- C++ check-only still runs frontend lowering.
- The shared check cache is still Rust-specific; generalized unit/header/C#
  dependency caching is future work.
