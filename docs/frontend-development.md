# Frontend Development: Shared Checks, Diagnostics, and Stage Controls

CFabric and cfpkg expose one shared frontend-development workflow for Rust,
C, C++, and future frontends such as C#. The goal is to make frontend failures
fast to isolate and diagnose without duplicating per-language check pipelines,
diagnostic formatters, or cfpkg plumbing.

For step-by-step command recipes and trace-reading instructions, see
[`frontend-debugging-cookbook.md`](frontend-debugging-cookbook.md).

The shared contract lives in:

- `src/frontend/driver.h` / `src/frontend/driver.c` — stages and CLI options
- `src/frontend/diag.h` / `src/frontend/diag.c` — structured diagnostics
- `src/frontend/frontend.h` / `src/frontend/frontend.c` — stage capabilities
- `src/runtime.c` (`cf_die`) — JSONL hook for generic compiler errors
- `src/main.c` — `--check-only` / `--stop-after` early-stop flow
- `tools/cfpkg/provider.h` / `provider.c` — shared check-option forwarding
- `tools/cfpkg/provider_rust.c` / `provider_generic.c` — provider build integration
- `tools/bench_frontend_check.py` — staged-check benchmark harness
- `tools/frontend_loop.py` — shared diagnose/repro/compile/fixture/reduce loop for all frontends
- `tools/rust_virtual_check.py` — Rust probe-scoped virtual-check wrapper and repro/fixture emitter (see [`rust-virtual-check.md`](rust-virtual-check.md))

## User-facing commands

### cfabric

```sh
cfabric --check-only --diag-format=jsonl file.rs
cfabric --check-only --lang=cpp file.cpp
cfabric --stop-after=parse file.rs
cfabric --stop-after=check --filter-file=src/main.rs --filter-symbol=main file.rs
cfabric --check-only --recover-check --max-errors=3 file.rs
cfabric --check-only --trace-unit=app --probe-unit=app file.rs
cfabric --frontend-info
```

Options:

| Option | Meaning |
| :--- | :--- |
| `--check-only` | Stop after frontend semantic checking; do not lower to backend codegen, emit, or link |
| `--stop-after=parse\|resolve\|check\|lower\|codegen\|emit` | Stop after the named stage, where supported by the selected frontend |
| `--diag-format=human\|jsonl` | Human-readable diagnostics (default) or one JSON object per line |
| `--virtual-check` | Rust: run probe-scoped specialization, checking, and validation-only lowering without codegen or object emission |
| `--probe=<spec>` | Rust virtual-check root (repeatable): `fn::<T>` / `name::<T>`, `Type::method`, `Type<Arg>::method::<U>`, `&Type::method`, qualified type args (`&crate::Type`), and exact/generated symbol probes `sym:<name>` / `sym_prefix:<prefix>` |
| `--virtual-deps=<auto\|full>` | Rust virtual-check dependency loading: `auto` (default) parses only crates matching probe declarations plus their dependency closure (failing back to full graph if any probe is unmatched); `full` parses the whole crate graph. No effect outside `--virtual-check` |
| `--timing` | Emit per-phase timing lines on stderr (parse, resolve, check, borrow+fold, lower) |
| `--filter-file=<substr>` | Restrict checking to matching source paths; C/C++ TUs are skipped before parsing. Rust filter options are check-only: pair with `--check-only` or `--stop-after=check` |
| `--filter-unit=<substr>` | Restrict checking to matching units/crates/projects; C/C++ TUs may match by path |
| `--filter-symbol=<substr>` | Restrict top-level checking to matching functions/constants/symbols |
| `--recover-check` | Collect recoverable Rust semantic errors at top-level function/constant boundaries instead of aborting on the first |
| `--max-errors=<n>` | Maximum diagnostics to collect; default is `20` when `--recover-check` is active without an explicit budget, otherwise `1` |
| `--trace-unit=<substr>` | Emit opt-in stage trace lines for matching units/paths |
| `--probe-unit=<substr>` / `--probe-file=<substr>` | Emit opt-in probe lines at checked stage boundaries for matching units/files |
| `--trace-resolution` | Trace method/function/associated-item/field resolution, generic-impl activation with bounds/candidates, and builtin fallbacks (filter with `CF_TRACE_RESOLUTION_MATCH=<substr>`) |
| `--frontend-info` | Print one JSON object per enabled frontend with supported stages |

`--check-only` and `--stop-after` return without writing an object or
executable and without entering the hosted/link emitters. The early-stop path
is opt-in; the normal compile pipeline keeps its existing behavior and passes
through the same stage checks as cheap false branches.

### cfpkg

`cfpkg check` forwards the same frontend-development controls through the
language provider:

```sh
cfpkg check --diag-format=jsonl
cfpkg check --diag-format=jsonl --stop-after=check
cfpkg check --file src/main.rs --symbol main
cfpkg check --unit app --diag-format=jsonl
cfpkg check --recover-check --max-errors=3 --diag-format=jsonl
cfpkg check --no-cache --diag-format=jsonl
```

| Option | Meaning |
| :--- | :--- |
| `--unit <id>` | Forwarded as `--filter-unit`; for Rust this matches the crate name |
| `--file <path>` | Forwarded as `--filter-file` |
| `--symbol <name>` | Forwarded as `--filter-symbol` |
| `--stop-after <stage>` | Forwarded as `--stop-after <stage>` |
| `--diag-format <fmt>` | Forwarded as `--diag-format <fmt>` |
| `--max-errors <n>` | Forwarded to cfabric for recovery error budgeting (recovery defaults to 20 when omitted) |
| `--recover-check` | Forwarded to cfabric; Rust checker collects multiple independent semantic errors |
| `--trace-unit <substr>` | Forwarded as `--trace-unit` |
| `--probe-unit <substr>` / `--probe-file <substr>` | Forwarded to cfabric probe hooks |
| `--trace-resolution` | Forwarded as `--trace-resolution` |
| `--no-cache` | Disables cfpkg caches for this run (`CFPKG_NO_CACHE=1`) and bypasses fingerprint reuse |

When any frontend-development check option is used, cfpkg does not reuse or
write the normal check fingerprint and never records a filtered or parse-only
run as a complete successful check. Existing trusted dependency check entries
are still reused for safe development runs (`--unit`, `--file`, `--stop-after`,
diagnostic/recovery options), except for a dependency explicitly targeted by
`--unit`/`--file` and for `--symbol` or resolution traces where dependency
items may be inspected. New check-cache entries are not written unless the
full check succeeds without development options.

## Stage model

```c
typedef enum {
    CF_STAGE_PARSE,
    CF_STAGE_RESOLVE,
    CF_STAGE_CHECK,
    CF_STAGE_LOWER,
    CF_STAGE_CODEGEN,
    CF_STAGE_EMIT
} CfStage;
```

Frontends advertise supported stages with:

```c
bool cf_frontend_supports_stage(CfLanguage language, CfStage stage);
```

Current capability table (also available from `cfabric --frontend-info`):

| Frontend | Supported stop stages | Notes |
| :--- | :--- | :--- |
| Rust | `parse`, `resolve`, `check`, `lower`, `codegen`, `emit` | `check-only` stops after check/borrow/fold, before IR lowering |
| C | `check`, `lower`, `codegen`, `emit` | `check`/`lower` use the frontend analysis path (`cf_analyze_c`) without backend codegen |
| C++ | `parse`, `check`, `lower`, `codegen`, `emit` | `parse` stops after the parser; `check`/`lower` currently stop before backend `cf_codegen` after frontend lowering/validation |
| Legacy/micro frontends | `emit` | `--check-only` deliberately reports an unsupported-stage error instead of silently compiling/linking |
| C# | not implemented yet | Real C# frontend should implement the shared contract from the start |

A frontend must only advertise a stage it can honor. If a language cannot
separate lowering from semantic checking yet, expose the coarse boundary
honestly rather than claiming `--check-only` is purely semantic.

## Diagnostic contract

### Human mode

Default output keeps the existing convention:

```text
cfabric: path/to/file.rs:12:5: rust: message
    source excerpt
        ^
```

Existing `cf_micro_diag_error_at()` callers keep working unchanged. Errors sent
directly through `cf_die()` also keep their existing human formatting.

### JSONL mode

With `--diag-format=jsonl`, diagnostics are written to stderr as one JSON
object per line:

```json
{"severity":"error","language":"rust","phase":"check","unit":"app","symbol":"main","code":null,"path":"src/main.rs","line":12,"column":5,"message":"mismatched types: expected i32, found bool","note":null}
```

Fields:

| Field | Meaning |
| :--- | :--- |
| `severity` | `error`, `warning`, or `note` |
| `language` | Frontend language name (`rust`, `c`, `cpp`, etc.) |
| `phase` | Current `CfStage` name (`parse`, `resolve`, `check`, `lower`, `codegen`) |
| `unit` | Source path, crate, translation unit, or project identifier when known |
| `symbol` | Function/constant/symbol name when known |
| `code` | Optional stable diagnostic code (currently `null`) |
| `path` | Source path |
| `line`, `column` | 1-based line/column; `column` may be `0` when the frontend has no column |
| `message` | Diagnostic text without the human `cfabric: path:line:` prefix |
| `note` | Optional related/expansion note (currently `null`) |

Frontends that already use `cf_micro_diag_*` automatically get JSONL support
through `cf_diag_on_die`. Frontends that have richer context should call
`cf_diag_set_context(phase, unit, symbol)` before emitting diagnostics so
JSONL records carry unit/symbol metadata. The Rust checker sets function-level
context around each checked function when JSON mode is active and restores the
parent context afterward.

For structured diagnostics beyond fatal first-error reporting, use
`cf_diag_emit()` / the `CfDiagSeverity` API in `src/frontend/diag.h`.

### Expanded-source line maps

Frontends that rewrite source before parsing (Rust macro expansion today) can
register an optional expanded-to-original line map:

```c
void cf_diag_register_source_map(const char *path,
                                 const char *expanded_source,
                                 const char *original_source,
                                 const int *line_map, int line_map_count);
```

`cf_micro_diag_set_source()` automatically selects the map by source pointer
or path. When a mapped diagnostic differs from the original source line, the
reported line points at the original source, source excerpts use the original
text, the column is reset to `0` unless the original line matches, and JSONL
`note` is set to `"in macro expansion"`. Frontends without a map behave exactly
as before.

## Current implementation details and limitations

- **Rust checking and filtering:** `rust_compile_pipeline()` checks
  `cf_driver_should_stop()` after each real stage. `--check-only` runs parse,
  mono/resolution, check, borrow checking, and folding, then stops before
  `rs_lower_module()` and `cf_codegen()`. Filters apply to top-level
  functions/constants, consumer-function passes, trait-impl validation, borrow
  checking, and folding; recursive callees and closures lazily checked from a
  matching root are carried into borrow/fold through each function's checked
  state. Filtered or development checks bypass the Rust trusted-crate check
  cache and fingerprint reuse, so they never record a partial check as a full
  success. Parsing/module loading still walks the input graph before semantic
  filtering.
- **Recovery base and Rust usage:** the shared driver defines
  `CfRecoveryFrame` plus `cf_recovery_begin()` / `cf_recovery_end()` /
  `cf_recovery_try_error()`, and `cf_micro_diag_v_error_at()` automatically
  routes through an active frame. Rust installs these frames at top-level
  function, constant, trait-definition supertrait, and trait-impl validation
  boundaries. Recoverable semantic errors are emitted
  immediately through `cf_diag_emit()` (human or JSONL), the failed item is
  skipped and marked `check_failed`, diagnostic/source/suppression state is
  restored, and checking continues with the next independent item.
  `--max-errors` (or the recovery default of 20) bounds collected diagnostics
  and stops further item checks once exhausted. Abort-on-first-error remains
  the default, parser/parse-time errors stay fatal. Direct references to failed
  functions/constants conservatively suppress follow-on errors in the dependent
  item; broader dependency-graph cascade suppression remains future work. Other
  frontends can reuse the same frame API at their own semantic item boundaries
  without changing their diagnostic call sites.
- **Source mapping:** Rust checker, constant checker, and borrow checker save
  and restore source path/text and JSONL phase/unit/symbol context around each
  item. Monomorphized copies inherit template source metadata, and synthetic
  core-prelude temporaries use the originating argument expression span instead
  of a synthetic prelude span. Rust macro expansion registers expanded-to-
  original line maps for each module; diagnostics remap to original source
  lines/excerpts, place the column at the first non-whitespace token of the
  mapped line, and add the `"in macro expansion"` note. Macro-definition origin
  chains (which macro definition arm produced a token) are still incomplete.
- **C:** check-only calls the existing C analysis pipeline, which lexes,
  preprocesses, and synthesizes/validates without backend codegen. With
  `--filter-file` or `--filter-unit`, nonmatching C translation units are
  skipped before analysis. C diagnostics currently have line but not column
  information for the legacy path.
- **C++:** parse stop is a true parser boundary. Check/lower stop before backend
  codegen, but the current frontend lowering pass still performs semantic
  validation while lowering; a future split should introduce a standalone
  semantic-check entry before lowering. Nonmatching C++ TUs are skipped before
  parsing when file/unit filters are active.
- **C#:** only the legacy `micro_csharp` emitter exists today and advertises
  only `emit`. A real C# frontend should register parse/resolve/check/lower/
  codegen stages and follow the extension checklist below.
- **Caching:** cfpkg's trusted dependency check cache remains Rust-specific.
  Development/filtered check options reuse existing dependency entries when
  safe but never write filtered results; repeated `--stop-after`/filtered
  checks also reuse a keyed frontend-result entry under `target/cfg/failures/`.
  `tools/frontend_loop.py` has a persistent focused result/object cache keyed by
  the executable bytes, normalized command, graph and crate source trees, and
  environment; hits skip parse/mono/check/borrow/fold entirely. A future
  generalized cache should move from result/object replay to unit-based
  checked-AST snapshots and include dependency files from C/C++ headers or C#
  project/generated sources.
- **Scoped diagnostic attribution:** `CfDiagScope` /
  `cf_diag_scope_enter()` / `cf_diag_scope_leave()` in `diag.h` save and restore
  source path/source-map plus phase/unit/symbol context. Frontends should use
  it around each unit/function/TU in parse, check, lower, and codegen so errors
  never inherit stale crate/module context.
- **Command reproduction:** `CFPKG_TRACE_COMMANDS=1` prints every process
  command cfpkg spawns, including exact per-object `cfabric` invocations; a
  failing process also prints the failing command automatically.
- **Resolution tracing:** `--trace-resolution` (or `CF_TRACE_RESOLUTION=1`)
  emits focused line-oriented lookup events for method, function, associated-
  item, and field/autoderef resolution, including receiver type, generic-impl
  activation/skip reasons with bounds/failed-bound/candidate counts, arity
  matches, and builtin fallback decisions. Field traces show smart-pointer
  unwraps, transparent wrapper unwraps, guard/Deref candidate lookups, and
  successful/failed resolution in both checker and lowering phases. Set
  `CF_TRACE_RESOLUTION_MATCH=<substr>` to narrow output to matching symbols,
  receivers, or details. The shared API is
  `cf_driver_trace_resolution_enabled()` / `cf_driver_trace_resolution()`.
- **Probe-scoped Rust virtual checks:** `--virtual-check --probe=<spec>`
  (`src/frontend/rust/mono.c`, `rust.c`, `parse_modules.inc`) reuses the same
  parse → mono → check/borrow/fold → lowering walk on probe-reachable functions
  only, discards emitted netlist nodes per function, and stops before codegen.
  Diagnostics carry `provenance` frames (probe root and instantiation chain)
  through `diag.h`/`diag.c`. `--virtual-deps=auto` prunes the crate graph by
  scanning source trees for probe declarations and their dependency closure,
  with full-graph fallback when any probe cannot be matched. See
  [`rust-virtual-check.md`](rust-virtual-check.md) for syntax, tooling, and
  limitations.
- **Focused Rust crate work:** when a crate graph has a `lower <crate>`
  directive (cfpkg per-crate object builds and `tools/frontend_loop.py --unit`),
  Rust graph reading, macro expansion, module scanning, prepasses, and full AST
  parsing are restricted to that crate's transitive dependency closure.
  Unrelated downstream crates are not loaded at all. Module symbol mangling uses
  a stable crate-plus-module-path id, so separate per-crate objects do not
  depend on loaded-crate enumeration for cross-object symbol identity.
  `tools/frontend_loop.py --unit` additionally writes a closure-only graph.
- **Probe/trace:** generic `--trace-unit`, `--probe-unit`, and `--probe-file`
  hooks emit opt-in lines such as
  `cfabric: trace stage=check-start unit=app path=...` and
  `cfabric: probe stage=check unit=app path=...` at stage boundaries for Rust,
  C, and C++. Per-item events are emitted when tracing/probing matches:
  `check-fn-start`/`check-fn-done`/`check-fn-failed`,
  `check-const-start`/`check-const-done`/`check-const-failed`, and
  `probe stage=check-item` with the symbol name. Rust's legacy `CF_RUST_TRACE`
  env variable remains supported for compatibility. `--dump-after` and
  per-expression trace hooks are still future work.
- **cfpkg provider helpers:** `cfpkg_append_check_flags()` is centralized in
  `tools/cfpkg/provider.c` and shared by the Rust and generic providers. A
  generic multi-unit check-plan interface for C++/C# providers is still future
  work.
- **Macro/synthetic source mapping:** macro-expanded diagnostics now map back
  to original invocation lines with the `"in macro expansion"` note and
  original-source excerpts, and synthetic prelude temporaries use their
  argument span. Exact token/column mapping inside a macro body and full
  definition-site origin chains remain a known diagnostic-quality gap.

## Known gaps and next improvements

These are the remaining priorities for making the shared helpers more useful
across Rust, C++, and C#:

1. **Richer source-origin diagnostics**
   - Preserve exact token/column positions and macro-definition origin chains
     in addition to the current original-line remapping.
   - Attach definition-site notes to compile-fail diagnostics and map generated
     statements to the originating call expression or macro argument token.

2. **Recovery hardening**
   - Extend cascade suppression through field types, trait resolution, and
     inferred signatures beyond the current call/constant dependency paths.
   - Extend item-boundary recovery beyond trait supertraits/impl validation to
     type and associated-item validation where independent.
   - Add tests ensuring failed items are never rechecked and state restoration
     is complete across nested/recursive checks and non-Rust frontends using
     the shared recovery frame.

3. **Provider and unit planning**
   - Add a generic multi-unit check-plan interface for C++/C# providers and
     select units in cfpkg before spawning cfabric.
   - Continue filtering earlier in Rust/parser-adjacent work where resolution
     permits without changing dependency semantics.

4. **True C++ semantic-check boundary**
   - Split semantic validation from IR lowering so `cfpp --check-only` /
     `cfpkg check --stop-after=check` can stop before lowering.
   - Today C++ check/lower stops before backend codegen, after frontend
     validation/lowering.

5. **Generalized check cache**
   - Move from Rust trusted-crate status to unit-based fingerprints plus
     dependency files.
   - Track C++ header dependencies and C# project/generated-source dependencies.
   - Keep development/filter checks isolated from normal cache entries.

6. **Benchmarks**
   - `tools/bench_frontend_check.py` now provides a repeatable parse/check/
     filtered/lower comparison harness with a synthetic Rust fixture.
   - Extend measurements to a real dependency graph and multi-TU C++ project,
     and verify normal compile performance is unchanged.

## Extending to a new frontend or improving one

1. **Register the frontend and stages**
   - Add/extend `CfLanguage` and dispatch in `src/frontend/frontend.c`.
   - Update `cf_frontend_supports_stage()` with only the stages the frontend
     can really stop after.
   - `cfabric --frontend-info` will include it automatically.

2. **Place stop checks at real boundaries**
   - Insert `if (cf_driver_should_stop(CF_STAGE_...))` after the matching
     parsing/resolution/checking/lowering/codegen step.
   - Free parser/module/unit state and call `cf_diag_clear_context()` /
     `cf_micro_diag_clear_source()` on early return.
   - `src/main.c` skips hosted/codegen/link output for early-stop runs and
     returns 0 after `cf_frontend_compile()` succeeds.

3. **Route diagnostics through the shared layer**
   - Prefer `cf_diag_set_context(phase, unit, symbol)` before checking a unit
     or function.
   - Use `cf_micro_diag_error_at()` where the frontend already has
     `path:line:column` + source state; it keeps human formatting and produces
     JSONL automatically.
   - Use `cf_diag_emit()` for non-fatal/structured diagnostics (the Rust
     recovery path is the current reference).
   - Keep source metadata on generated/monomorphized/closure functions so
     diagnostics point at the right location.
   - If the frontend expands/rewrites source text, register an expanded-source
     line map with `cf_diag_register_source_map()` so diagnostics map back to
     original lines without per-diagnostic special cases.
   - Use `cf_driver_trace_resolution()` for opt-in symbol/method resolution and
     generic-instantiation decisions instead of temporary environment-gated
     `fprintf` blocks.

4. **Install recovery at semantic item boundaries**
   - Use `CfRecoveryFrame` + `cf_recovery_begin()` / `setjmp(frame.env)` /
     `cf_recovery_end()` around independent declarations/functions, never around
     parser or macro-expansion state.
   - Keep normal diagnostics via `cf_micro_diag_error_at()`; with an active
     frame they automatically emit recoverable diagnostics and unwind.
   - Save/restore source and context state in the recovery branch, and mark
     failed items so later passes do not treat them as successfully checked.

5. **Honor filters in top-level check loops**
   - Check `cf_driver_filter_active()` before walking top-level
     functions/declarations, and use
     `cf_driver_match(unit, path, symbol)` to decide whether to check an item.
   - Do not skip recursive dependencies needed to type-check a matching root;
     filters are for selecting check roots, not for pretending dependencies
     do not exist.

6. **Wire cfpkg provider forwarding**
   - `CfPkgBuildRequest` already carries:
     `check_stop_after`, `diag_format`, `filter_file`, `filter_unit`,
     `filter_symbol`, `max_errors`, `recover_check`, `check_no_cache`,
     `trace_unit`, `probe_unit`, `probe_file`.
   - New providers should append the corresponding cfabric flags when
     `request->check_only` is set using the shared
     `cfpkg_append_check_flags()` helper in `provider.c`.
   - Use `--check-only` for real frontend-only checks. Do not silently fall
     back to `--emit-only` for a frontend that claims check-only support.
   - For multi-unit providers (future C++/C# plans), select units first and
     invoke cfabric per selected unit or pass a unit plan; do not compile and
     link the whole target in check mode.

7. **Tests**
   - Add a Rust/C/C++ fixture to `tests/cfpkg/test_cfpkg.py` or a dedicated
     frontend test suite.
   - Cover: JSONL schema, `--stop-after` stages, no output artifact on
     check-only, symbol/file/unit filters, recovery/error budgets, source path
     restoration, opt-in trace/probe hooks, unsupported-stage errors, and
     provider pass-through.
   - `test_frontend_check_driver_options` and
     `test_frontend_helper_recovery_filtering_source_trace` are the current
     reference tests.

## Benchmarks

Use `tools/bench_frontend_check.py` to compare staged checks for one or more
source files. With no file argument it generates a synthetic Rust fixture:

```sh
python3 tools/bench_frontend_check.py
python3 tools/bench_frontend_check.py --repeat 5 --filter-symbol main bench/rust/raytracer.rs
python3 tools/bench_frontend_check.py --json file.cpp
```

Example run on a development host with the synthetic Rust fixture:

| Mode | Median ms | Relative to check |
| :--- | ---: | ---: |
| `parse` (`--stop-after=parse`) | 31.1 | 0.49 |
| `check` (`--check-only --stop-after=check`) | 64.1 | 1.00 |
| `check+filter:main` | 33.5 | 0.52 |
| `lower` (`--stop-after=lower`) | 74.2 | 1.16 |

The script is intended for relative comparisons and regression checks; record
timings on the target host rather than treating these numbers as absolute.

## Development loop and inspection

Normal development builds should not use ASAN by default:

```sh
make -j16 cfabric cfpkg
```

Use the targeted check path while fixing frontend errors:

```sh
# One package/target/unit through cfpkg
cfpkg check --diag-format=jsonl --stop-after=check --file src/main.rs

# Direct cfabric on a single frontend input
./cfabric --check-only --diag-format=jsonl input.rs
./cfabric --stop-after=parse input.cpp

# Inspect stage capabilities
./cfabric --frontend-info
```

For deep state inspection, use a normal `-O0 -g`/debug build and `gdb` on
`cf_micro_diag_error_at` / `cf_diag_on_die` / `rs_check_error_at`, or gate
temporary trace output behind an env variable (for example `CF_RUST_TRACE=1`).
Do not leave unconditional debug `fprintf` calls in the compiler hot path.

Reserve ASAN builds for memory bugs (`make asan` is the opt-in sanitizer build
target); switch back to the normal build before measuring or shipping
performance.
