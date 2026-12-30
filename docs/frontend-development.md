# Frontend Development: Shared Checks, Diagnostics, and Stage Controls

CFabric and cfpkg expose one shared frontend-development workflow for Rust,
C, C++, and future frontends such as C#. The goal is to make frontend failures
fast to isolate and diagnose without duplicating per-language check pipelines,
diagnostic formatters, or cfpkg plumbing.

The shared contract lives in:

- `src/frontend/driver.h` / `src/frontend/driver.c` — stages and CLI options
- `src/frontend/diag.h` / `src/frontend/diag.c` — structured diagnostics
- `src/frontend/frontend.h` / `src/frontend/frontend.c` — stage capabilities
- `src/runtime.c` (`cf_die`) — JSONL hook for generic compiler errors
- `src/main.c` — `--check-only` / `--stop-after` early-stop flow
- `tools/cfpkg/provider.h` — check options forwarded to providers
- `tools/cfpkg/provider_rust.c` / `provider_generic.c` — provider flag forwarding

## User-facing commands

### cfabric

```sh
cfabric --check-only --diag-format=jsonl file.rs
cfabric --check-only --lang=cpp file.cpp
cfabric --stop-after=parse file.rs
cfabric --stop-after=check --filter-file=src/main.rs --filter-symbol=main file.rs
cfabric --frontend-info
```

Options:

| Option | Meaning |
| :--- | :--- |
| `--check-only` | Stop after frontend semantic checking; do not lower to backend codegen, emit, or link |
| `--stop-after=parse\|resolve\|check\|lower\|codegen\|emit` | Stop after the named stage, where supported by the selected frontend |
| `--diag-format=human\|jsonl` | Human-readable diagnostics (default) or one JSON object per line |
| `--filter-file=<substr>` | Restrict top-level checking to matching source paths |
| `--filter-unit=<substr>` | Restrict top-level checking to matching units/crates/projects |
| `--filter-symbol=<substr>` | Restrict top-level checking to matching functions/constants/symbols |
| `--max-errors=<n>` | Reserved for recovery mode; currently abort-on-first-error remains the default |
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
cfpkg check --no-cache --diag-format=jsonl
```

| Option | Meaning |
| :--- | :--- |
| `--unit <id>` | Forwarded as `--filter-unit`; for Rust this matches the crate name |
| `--file <path>` | Forwarded as `--filter-file` |
| `--symbol <name>` | Forwarded as `--filter-symbol` |
| `--stop-after <stage>` | Forwarded as `--stop-after <stage>` |
| `--diag-format <fmt>` | Forwarded as `--diag-format <fmt>` |
| `--max-errors <n>` | Forwarded to cfabric; recovery is not enabled yet |
| `--recover-check` | Accepted for future recovery support; currently does not collect multiple errors |
| `--no-cache` | Disables cfpkg caches for this run (`CFPKG_NO_CACHE=1`) and bypasses fingerprint reuse |

When any frontend-development check option is used, cfpkg does not reuse or
write the normal check fingerprint and does not use the Rust trusted-crate
check cache. This avoids recording a filtered or parse-only run as a complete
successful check.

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

## Current implementation details and limitations

- **Rust:** `rust_compile_pipeline()` checks `cf_driver_should_stop()` after
  each real stage. `--check-only` runs parse, mono/resolution, check, borrow
  checking, and folding, then stops before `rs_lower_module()` and
  `cf_codegen()`. Filters apply to top-level checked functions and constants;
  recursive callees needed by matching roots are still followed. Existing
  trusted-crate check-cache behavior is preserved when no development filter
  or stop option is active.
- **C:** check-only calls the existing C analysis pipeline, which lexes,
  preprocesses, and synthesizes/validates without backend codegen. C diagnostics
  currently have line but not column information.
- **C++:** parse stop is a true parser boundary. Check/lower stop before backend
  codegen, but the current frontend lowering pass still performs semantic
  validation while lowering; a future split should introduce a standalone
  semantic-check entry before lowering.
- **C#:** only the legacy `micro_csharp` emitter exists today and advertises
  only `emit`. A real C# frontend should register parse/resolve/check/lower/
  codegen stages and follow the extension checklist below.
- **Recovery:** the driver parses `--max-errors` and `--recover-check`, but
  current behavior remains abort-on-first-error. Recovery belongs at
  declaration/function boundaries in semantic phases, never as parser-wide
  recovery.
- **Caching:** cfpkg's trusted dependency check cache is still Rust-specific.
  A future generic unit cache should key by frontend binary hash, stage/flags,
  source/generated inputs, transitive dependencies, and depfiles from C/C++ or
  C#.
- **Probe/trace:** `trace_unit`, `probe_unit`, and `probe_file` are present in
  `CfDriverOptions` as extension points. Rust traces are gated behind
  `CF_RUST_TRACE`; generic probe/trace wiring is planned.
- **Filtering scope:** Rust filtering currently selects top-level functions and
  constants in the checker. Trait/impl checks, borrow checking, folding, and
  module/crate parsing can still inspect code outside the filter. C/C++
  filtering at unit selection time is not wired yet.
- **Macro/synthetic source mapping:** macro-expanded and core-prelude-generated
  statements can retain synthetic concatenated lines or temp-variable spans
  rather than pointing to the original macro call/token. This is a known
  diagnostic-quality gap.

## Known gaps and next improvements

These are the current priorities for making the shared helpers more useful
across Rust, C++, and C#:

1. **Source mapping fidelity**
   - Preserve physical source spans and macro-expansion origins separately.
   - Map generated/synthetic statements back to the originating call expression
     or macro argument token.
   - Add expansion-origin notes to human and JSONL diagnostics.
   - Propagate correct source metadata into closure, template, and
     monomorphized copies.

2. **Rust multi-error recovery**
   - Make `--recover-check` and `--max-errors=N` collect multiple semantic
     errors instead of aborting on the first one.
   - Recover only at top-level function/constant/declaration boundaries in
     semantic phases.
   - Never recover inside parser, macro-expansion, or module-loading state.
   - Keep abort-on-first-error as the default and suppress cascade errors from
     a failed declaration.

3. **More aggressive filtering**
   - Apply Rust filters to borrow checking, folding, trait/impl checks, and
     consumer-function passes where safe.
   - Skip unrelated C/C++ translation units during unit selection and parsing
     rather than only suppressing codegen.
   - Ensure filtered/development checks never update normal fingerprint or
     trusted-check cache state.

4. **True C++ semantic-check boundary**
   - Split semantic validation from IR lowering so `cfpp --check-only` /
     `cfpkg check --stop-after=check` can stop before lowering.
   - Today C++ check/lower stops before backend codegen, after frontend
     validation/lowering.

5. **Generic probe/trace hooks**
   - Wire `--probe-unit`, `--probe-file`, `--trace-unit`, and `--dump-after`
     into frontends.
   - Replace Rust-specific trace environment variables with shared trace hooks
     (keeping old names as compatibility aliases during transition).

6. **Generalized check cache**
   - Move from Rust trusted-crate status to unit-based fingerprints plus
     dependency files.
   - Track C++ header dependencies and C# project/generated-source dependencies.
   - Keep development/filter checks isolated from normal cache entries.

7. **Shared cfpkg provider helpers**
   - Centralize `append_check_flags()` in shared provider code rather than
     duplicating it in `provider_rust.c` and `provider_generic.c`.
   - Add a generic multi-unit check-plan interface for future C++/C# providers.

8. **Benchmarks**
   - Record full check vs `--check-only` vs `--stop-after=parse` on ripgrep and
     a multi-TU C++ project.
   - Measure filtered/incremental runs and verify normal compile performance is
     unchanged.

Recommended implementation order for immediate Rust/ripgrep work:
**diagnostic source mapping → Rust recovery boundaries → aggressive filtering**,
then C++ filtering/semantic boundary, generic tracing/probe hooks, cache
generalization, and benchmarks.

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
   - Use `cf_diag_emit()` for non-fatal/structured diagnostics as recovery is
     added.
   - Keep source metadata on generated/monomorphized/closure functions so
     diagnostics point at the right location.

4. **Honor filters in top-level check loops**
   - Check `cf_driver_filter_active()` before walking top-level
     functions/declarations, and use
     `cf_driver_match(unit, path, symbol)` to decide whether to check an item.
   - Do not skip recursive dependencies needed to type-check a matching root;
     filters are for selecting check roots, not for pretending dependencies
     do not exist.

5. **Wire cfpkg provider forwarding**
   - `CfPkgBuildRequest` already carries:
     `check_stop_after`, `diag_format`, `filter_file`, `filter_unit`,
     `filter_symbol`, `max_errors`, `recover_check`, `check_no_cache`.
   - New providers should append the corresponding cfabric flags when
     `request->check_only` is set (the Rust and generic providers have
     `append_check_flags()` helpers as examples; consider centralizing this
     helper in `provider.c` when adding more providers).
   - Use `--check-only` for real frontend-only checks. Do not silently fall
     back to `--emit-only` for a frontend that claims check-only support.
   - For multi-unit providers (future C++/C# plans), select units first and
     invoke cfabric per selected unit or pass a unit plan; do not compile and
     link the whole target in check mode.

6. **Tests**
   - Add a Rust/C/C++ fixture to `tests/cfpkg/test_cfpkg.py` or a dedicated
     frontend test suite.
   - Cover: JSONL schema, `--stop-after` stages, no output artifact on
     check-only, symbol/file/unit filters, unsupported-stage errors, and
     provider pass-through.
   - `test_frontend_check_driver_options` is the current reference test.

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
