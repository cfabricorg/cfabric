# Rust Virtual Check: Probe-Scoped Specialization Diagnostics

`--virtual-check` is a Rust frontend diagnostic mode for reproducing and
debugging cross-crate generic specialization issues without compiling the whole
crate graph through lowering/codegen.

It runs the **same** Rust frontend pipeline used by normal compilation:

1. parse and module/cfg resolution
2. generic monomorphization / specialization (`rs_mono_module`)
3. type checking, borrow checking, and constant folding
4. validation-only lowering (the normal lowering walk, with the emitted netlist
   discarded per function)
5. stop before backend codegen/object emission

Rather than checking every function in every crate, virtual check starts from
explicit `--probe` roots, instantiates only the specializations needed by those
roots, and validates only functions reachable from them.

## Quick start

```sh
# Probe one generic specialization in a crate graph
./cfabric --virtual-check --diag-format=jsonl --timing \
  --probe 'to_value::<&str>' \
  --crate-graph target/cfg/rust-crates.txt \
  crates/core/main.rs

# Probe a generic method on a concrete type
./cfabric --virtual-check --diag-format=jsonl \
  --probe 'NoColor<IoStandardStreamLock>::flush' \
  --crate-graph target/cfg/rust-crates.txt \
  crates/core/main.rs

# Run several probes in one pass
./cfabric --virtual-check --diag-format=jsonl \
  --probe 'to_value::<&str>' \
  --probe 'NoColor<IoStandardStreamLock>::flush' \
  --crate-graph target/cfg/rust-crates.txt \
  crates/core/main.rs
```

For a single-file / self-contained fixture:

```sh
./cfabric --virtual-check --diag-format=jsonl \
  --probe 'generic::<Marker>' fixture.rs
```

Use the wrapper tool for a nicer summary and automatic repro output:

```sh
tools/rust_virtual_check.py \
  --source crates/core/main.rs \
  --crate-graph target/cfg/rust-crates.txt \
  --probe 'to_value::<&str>' \
  --timing
```

## CLI options

| Option | Meaning |
| :--- | :--- |
| `--virtual-check` | Enable probe-scoped specialization/check/lowering-validation mode. Implies stopping before backend codegen; no object is written. |
| `--probe=<spec>` | Probe root (repeatable; at least one required). See probe syntax below. |
| `--virtual-deps=auto\|full` | Dependency loading mode. `auto` (default) prunes the crate graph to crates whose source declares a probe target plus their transitive dependency closure. `full` parses every crate in the graph. |
| `--timing` | Emit per-phase `cfabric: timing phase=... ms=...` lines on stderr (also supported for normal pipelines). |
| `--diag-format=jsonl` | Include structured Rust diagnostics; JSONL diagnostics from virtual check include a `provenance` array. |

`--virtual-check` is deliberately separate from the generic stage/filter
options:

- `--check-only` / `--stop-after=check` stop before lowering validation. They do
  not seed specialization from probes or prune dependency crates.
- `--filter-file` / `--filter-unit` / `--filter-symbol` are check-stage filters
  and are **rejected** with `--virtual-check`; use `--probe` to select roots
  instead. Filter options must otherwise be paired with `--check-only` or
  `--stop-after=check`.
- `--stop-after=parse`/`resolve` cannot be combined with `--virtual-check`;
  virtual check must reach specialization/validation.

## Probe syntax

Probe specs select a concrete root function or method through the frontend's
normal name/impl lookup.

### Functions

| Form | Meaning |
| :--- | :--- |
| `name` | Concrete function `name`, or a unique function whose name matches after module mangling. |
| `name::<T>` / `fn:name::<T>` | Instantiate generic function `name` with concrete type argument(s) `T`. Multiple args use commas: `convert::<i32, String>`. |
| `qualifier::name::<T>` | Qualified free-function probe; the qualifier's final segment selects candidates by crate name or source path (for example `serde_json::to_value::<&str>`). |

### Methods

| Form | Meaning |
| :--- | :--- |
| `Type::method` | Method on concrete/non-generic receiver type. |
| `Type<Arg>::method` | Method on a generic receiver instantiated with concrete argument(s). |
| `Type<Arg>::method::<U>` | Generic method with its own type arguments (`U`). |
| `&Type::method` | Method from a trait/inherent impl registered for a reference receiver (`__cf_ref1_Type`). |
| `method:Type<Arg>::method::<U>` | Explicit method-probe prefix (avoids ambiguity with qualified paths). |

Supported probe type syntax in generic argument lists includes primitives,
`str`, references (`&T`, `&mut T`, `&'a T`), slices (`[T]`), tuples, and
user structs/enums (including generic arguments). Const-generic/array type
arguments are not yet supported. A generic method requires its own type
arguments; a generic receiver type without arguments resolves to the template
when possible.

### Examples from the ripgrep debugging loop

- `to_value::<&str>` — checks `serde_json`'s generic `to_value` specialization.
- `serde_json::to_value::<&str>` — qualified variant when names collide.
- `NoColor<IoStandardStreamLock>::flush` — checks termcolor's generic wrapper
  method instance.
- `Parsed<i32>::map_it::<i32>` — generic method on a generic receiver.

## Diagnostics and provenance

A failing virtual probe uses the normal diagnostic path, so human and JSONL
formats match the rest of the frontend. Virtual mode additionally records
provenance frames:

- `probe: <spec>` — root probe being checked
- `mono_fn: <symbol>` (JSONL frames appear as strings) — function body whose
  specialization triggered the error
- `instantiate: <template><args> <- <caller>` — generic instantiation chain

Example JSONL error:

```json
{"severity":"error","language":"rust","phase":"resolve","unit":"main","symbol":null,"code":null,"path":"fixture.rs","line":5,"column":1,"message":"type 'Marker' does not implement trait 'Need' required by 'generic'","note":null,"provenance":["probe: generic::<Marker>","instantiate: generic<Marker>"]}
```

Human output prints the same frames as indented `in ...` lines. Check/lower
errors also carry probe provenance plus the normal `symbol`/`path`/`line`
fields, which identify the specialized function and source location.

## Virtual dependency loading (`auto` vs `full`)

Large crate graphs are expensive to parse even when only one specialization is
under investigation. In `--virtual-deps=auto` (default), virtual check scans
crate source trees for probe declaration patterns:

- function probes require a matching `fn <name>` declaration
- method probes require both a matching receiver-type declaration (`struct`,
  `enum`, `union`, `trait`, or `type`) and a matching method `fn` declaration
- qualified free-function probes also filter by the crate qualifier

It then parses only matching crates plus their transitive dependency closure.
If **any** probe has no matching crate (for example a macro-generated target),
virtual check falls back to parsing the full graph rather than silently pruning
away a probe root. `--virtual-deps=full` always parses the full graph and is
useful when comparing results or debugging the pruning heuristic.

Timing lines report the selected crates, for example:

```text
cfabric: virtual-deps crates=6/37 probes=1
cfabric: timing phase=parse ms=510.7 path=.../main.rs
cfabric: timing phase=resolve ms=6.5 path=.../main.rs
cfabric: timing phase=check ms=3.6 path=.../main.rs
cfabric: timing phase=borrow+fold ms=0.0 path=.../main.rs
cfabric: timing phase=lower ms=1.0 path=.../main.rs
```

This is intentionally scoped to virtual mode; normal compilation and cfpkg
builds follow their existing graph/focused-crate loading behavior.

## `tools/rust_virtual_check.py`

`tools/rust_virtual_check.py` is a thin workflow wrapper around the cfabric
flags above. It does not implement any compiler logic.

```sh
tools/rust_virtual_check.py \
  --source crates/core/main.rs \
  --crate-graph target/cfg/rust-crates.txt \
  --probe 'to_value::<&str>' \
  --probe 'NoColor<IoStandardStreamLock>::flush' \
  --timing
```

Options:

- `--cfabric PATH` — cfabric executable (otherwise `PATH` / repository root)
- `--source PATH` — root/source file passed to cfabric
- `--crate-graph PATH` — crate graph for cross-crate probing
- `--probe SPEC` — repeatable probe root
- `--virtual-deps auto|full` — forwarded dependency mode
- `--timing` — show timing and virtual-deps lines
- `--pass-through` — print raw cfabric output instead of the parsed summary
- `--emit-fixture DIR` — emit a regression artifact on failure
- `--reduce-time SECONDS` — time budget for single-file reduction

### Automatic fixture/repro emission

On failure, `--emit-fixture DIR` writes artifacts:

- **Single-file probe** (no `--crate-graph`): greedily removes line chunks while
  preserving the first diagnostic's `message`, then writes
  `DIR/<stem>_virtual_probe.rs` and a matching `.toml` fixture descriptor
  (`--virtual-check --probe ...`, `expect_exit = 1`, and a JSONL
  `message_contains` expectation). The emitted fixture can be run directly with
  `tools/frontend_loop.py fixture run`.
- **Crate-graph probe**: writes `DIR/<stem>_virtual_probe.json` with the exact
  command, probe list, source/graph paths, and parsed diagnostics/provenance,
  plus an executable `DIR/<stem>_virtual_probe.sh` replaying the failing command.
  Standalone cross-crate minimization is not automatic yet; the record keeps the
  deterministic repro for manual fixture extraction.

Example:

```sh
tools/rust_virtual_check.py \
  --source tests/frontends/fixtures/rust/virtual_probe_error.rs \
  --probe 'generic::<Marker>' \
  --emit-fixture /tmp/vrepro --reduce-time 5
```

## Recommended debugging loop

1. Reproduce the failing real compilation/partition once to get the exact symbol
   or call site.
2. Express the issue as one or more `--probe` specs.
3. Run `tools/rust_virtual_check.py` with `--timing`; use `--virtual-deps=auto`
   for fast iteration.
4. Inspect `provenance`/`symbol`/type mismatch details; write a small standalone
   fixture first when possible.
5. Fix the shared frontend path.
6. Re-run the probe and emitted fixture, then the small crate graph, then a
   focused partition, and only at the end the full `cfpkg build`.

Virtual check is a diagnostic aid, not a replacement for the final real build:
always confirm with the normal frontend/`cfpkg build` gate.

## Current limitations

- Probe execution stops at the first fatal diagnostic; per-probe recovery for
  reporting multiple failing probes in one run is not implemented yet.
- Probes target functions/methods; standalone constant/type probes are not
  implemented.
- Const-generic and fixed-array type arguments in probe syntax are not yet
  parsed.
- Provenance for check/lower diagnostics includes probe roots and symbol
  location; full caller-chain provenance is currently recorded for
  monomorphization instantiation errors.
- Validation-only lowering still walks the normal lowering implementation for
  reachable functions and discards the emitted netlist per function; it does not
  emit objects or machine code.
- Cross-crate `--emit-fixture` produces a structured repro script/record rather
  than a self-contained minimized source fixture.
