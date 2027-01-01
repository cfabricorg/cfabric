# Rust Frontend Audit and Bottom-Up Plan

This document is the reference audit of `src/frontend/rust/` and the working
plan for replacing its approximation layers with a real semantic foundation.
Progress is validated against real crate test suites, not only the curated
micro/fixture corpora.

## 1. Current state (audit)

The frontend is ~128K lines of C. Correctness for external crates is maintained
by layered compatibility behavior: 56 registered shims (`src/frontend/rust/shims.c`),
53 synthetic prelude structs registered by name (`parse.c:register_prelude_enums`),
1,180 lines of parse-time `core::`/`alloc::` rewrites (`core_prelude.inc`),
82 `cf_rust_*` runtime functions duplicated between `src/runtime.c` and a C
string literal in `src/main.c`, and 3,319 explicit `RS_STR_EQ` name comparisons
(plus 914 `named()` wrappers).

### 1.1 Structural findings

| Area | Evidence | Impact |
|---|---|---|
| Name-based type identity | `ast.c:840` `rs_find_enum`, `ast.c:947` `rs_find_struct`, `ast.c:839` `rs_lookup_line` picks declarations by nearest line across files/crates | Cross-crate/prelude name collisions; wrong enum/struct resolution |
| `#[non_exhaustive]` dropped | `parse.c:16194` consumes the attribute and stores nothing | Foreign non-exhaustive enums are checked as exhaustive |
| String-mangled generic identity | `parse.c:1123` `mangle_type_suffix`, `parse.c:2634` `instantiate_generic_struct` (256-byte name buffers, `__f<N>` collision suffix) | Type identity is a generated display name; name-prefix tests (`Box__`, `Vec__`, `_rs_closure_`, `_rs_mN__`) leak into semantics |
| Fixed generic limits | `internal.h` `type_params[8]`, `template_args[8]`, `trait_arg_types[4]`, `substitutions[4]`; 107 local `args[8]`, 123 local `sids[8]`; negative SID placeholders (`RS_TYPE_PARAM_SID_BASE`) | Silent truncation / missing support for wider generics |
| Mono before check | `rust.c:344` `rs_mono_module()` runs before `rust.c:418` `rs_check_module()`; `mono.c:3051` `infer_arg_type`, `mono.c:14055` `mono_expr`; `check.c:6683` `specialize_shared_fn` | Two type-inference engines that disagree; stale types/bindings; duplicate specializations |
| Unbounded associated-type recursion | `parse.c:2530` `resolve_blanket_assoc_type` calls `subst_generic_type(..., depth=0)` at `parse.c:2575`, which calls back into it | Compiler segfault (`rc=139`) compiling `rand` in the bstr test graph |
| Heuristic trait/method dispatch | `check.c:6218` name-mangled `<Type>__<Trait>__<method>`; `check.c:6410` `find_overloaded_method` returns the first match (`best_score` never updated); `check.c:6588` `fn_name_token_score` substring matching; `check.c:6461` depth-limited trait dispatch | Wrong overloads and return types; blanket-impl failures; e.g. `Result<(), Infallible>::result(&())` returns `&()` |
| Text-rewriting macro preprocessor | `parse.c:29331` `expand_macro_rules` scans raw source with `strstr` for `pin_project!`, `delegate_*`, `generate!`, `new_key_type!`, `float_const_impl!`, `cfg_if!`, `prelude!`, `s!`, `macro name(...)`; `parse_modules.inc:3352` `mg_expand_bitflags`; `:3628` `mg_expand_includes` | Macro support is a string rewriter with hard-coded macro names, not token-tree expansion |
| Project-specific compiler special cases | Iocraft: `parse.c:16185` `#[with_layout_style_props]`, `parse.c:16207` `#[iocraft(...)]` ignored, `parse.c:17317` retries `iocraft::` path, `parse_modules.inc:2787`/`:2963` `iocraft_macros`; termcolor: `lower_expr.inc:9212-9215` `NoColor`/`Ansi`/`WriterInner`/`LossyStandardStream`; `lower_expr.inc:3728` `AnyComponent`; ripgrep FLAGS comment `lower_expr.inc:18707` | Correctness depends on third-party crate/type names |
| Scattered std modeling | `core_prelude.inc` (1,180 lines), 53 synthetic prelude structs, `parse.c:7622`/`:8559`/`:8592`/`:12176` intercepts, `check.c:10694` `catch_unwind` pass-through, `std::thread::panicking()` hardcoded false | Missing std surface blocks real crates (`std::thread::Builder::new`, `core::ptr::copy_nonoverlapping`); behavior differs from Rust |
| Panic/assert/drop model | `parse.c:12478-12590` discards `assert!`/`assert_eq!`/`assert_ne!`/`panic!` messages and args; `src/runtime.c:2078` and `src/main.c:2476` print `panicked at 'explicit panic'` / `assertion failed at line %d`; `setjmp`/`longjmp`, fixed `cf_panic_jbs[256]`; no payload/unwind drops | Unreadable test failures; `#[should_panic]` cannot match messages; scopeguard drop/catch_unwind tests fail |
| Duplicated runtime | 82 `cf_rust_*` names are common to `src/runtime.c` and `src/main.c:2454-3370` (956-line string literal) | Two hand-maintained copies of the std runtime |
| Giant name-dispatched lowering | `lower_expr.inc:8787` `method()` 5,009 lines / 217 `RS_STR_EQ`; `:13796` `lower_receiver_method()` 1,506 lines / 92; `:15302` `enum_method()`; `:1492` `path_expr()`; 291 `lower_container_name_starts` calls; stale-binding workaround `lower_calls.inc:896` | Large blast radius and fragile name-driven behavior |
| Validation harness gaps | `tools/cfpkg/commands.c:7253` `run_test_artifact` runs serially (`:7346`); only lib/bin specs are built (`:7398-7425`), no `tests/*.rs`; `should_panic` accepts any nonzero exit (`:7345-7352`), including SIGSEGV | Crate suites cannot be trusted as an oracle; `simdutf8` reports 0 tests although `tests/tests.rs` has 15 |
| Debug leftovers | `parse_modules.inc:1663-1687` writes `/tmp/opencode/...` for hardcoded module IDs and matches `iocraft-0.9.7/src/event.rs`; many `CF_RUST_DEBUG_*` / `CF_RUST_NO_*` switches | Production compiler code contains workspace paths and debug toggles |

### 1.2 Baseline test results (measured at start of this work)

Commands: `CFPKG_HOME=/tmp/opencode/cfpkg-home cfpkg check --lib`,
`... cfpkg test --no-run`, `... cfpkg test`.

| Suite / crate | check | test build | runtime | Blocker |
|---|---:|---:|---|---|
| `test_book.py` | - | 76/76 pass | 76/76 pass | none |
| Rust fixtures | - | - | 70/70 pass | none |
| `test_microrust.py` | - | - | 422/430 pass | remaining 8 pre-existing failures: 2 SIGSEGV, 5 semantic/closure-generic, 1 IR dump assertion |
| cfg-if | ok | ok | 3/3 pass | none (includes integration test `tests/xcrate.rs`) |
| scopeguard | ok | ok | 4 pass / 4 fail | Drop/catch_unwind/unwind semantics |
| simdutf8 | ok | ok | 11/11 pass | none (integration tests now built and run) |
| ryu | ok | fail | - | build script `cpufeatures` fails |
| log | ok | fail | - | `sval` `struct '_rs_m...__Extract' has no field 'set'` (fn-local types collide) |
| memchr | ok | fail | - | quickcheck `tester.rs:355` `Result__()__Infallible__result` |
| regex-syntax | ok | fail | - | test build lowers a huge test fn (`parse_set_class_open`) past `MAX_NODES` |
| aho-corasick | ok | ok | 50 pass / 12 fail / 93 timeout / 8 signal (163) | packed searcher build fails (`panic!("failed to build packed searcher")`); NFA/default search hangs; SIGSEGV |
| globset | ok | fail | - | test build: `Candidate::new(path)` infers `PathWrapper` for `&str` (`src/lib.rs:1272`) |
| bstr | ok | fail | - | quickcheck `VecShrinker` generic field type; unicode-segmentation `size_hint`; rand_core assoc type; etc. |
| quickcheck | - | fail | - | `arbitrary.rs:328` `VecShrinker::next_element` aggregate mismatch (`want Vec<P0>, got &_`) |
| ripgrep | - | link fail | hangs | `__cf_iter_12__for_byte_line_with_terminator`; search hang; CLI behavior |

Previous performance measurements (to preserve): aho-corasick cold check
0.132 s vs cargo 0.532 s, build 0.251 s vs 0.805 s, `test --no-run` 0.507 s
vs 1.444 s; warm no-op ~0.010 s vs cargo 0.012-0.013 s; regex-syntax cold
check 0.206 s vs 0.652 s, build 0.360 s vs 1.006 s; direct regex-syntax
cfabric compile ~0.33 s, code 1.41 MB.

## 2. Target architecture (bottom-up)

### A. Lexing, parsing, macros
- Parse source once into an AST/token stream; macro expansion operates on
  token trees with hygiene and repetition rules, not raw text passes.
- Built-in macros (`assert*`, `panic!`, `format_args!`, `env!`, `include!`,
  etc.) are explicit parser/expander entries with real source locations and
  message preservation.
- Proc-macro handling is explicit and general (or reported as unsupported);
  the core parser must not test crate or type names such as iocraft/termcolor.

### B. Symbols and scopes
- Every item has a stable `DefId` (crate, module, item index) and a lexical
  scope. Type/trait/function/impl references resolve to `DefId`s through
  scoped tables; names are only for diagnostics and linkage.
- Prelude items are normal definitions in a lower-priority prelude scope and
  are never overwritten in place by user definitions.
- Remove line-number-based lookup (`rs_lookup_line`); record and enforce
  `#[non_exhaustive]`; give fn-local types unique scoped identities.

### C. Types and generics
- Interned canonical `Type` = kind + `DefId` + explicit type/const arguments.
  No string-mangled identity and no `[8]`/`[4]` truncation.
- One substitution/instantiation engine with cycle/depth detection.
- Check generic templates first; specialize checked typed ASTs afterwards.
  Remove duplicate inference in `mono.c` and the parallel specialization path
  in `check.c`.

### D. Traits, impls, borrow, drop, unwind
- Trait/impl identity by `DefId`; select a unique best candidate or report
  ambiguity. Remove substring scoring and first-match overload selection.
- Real panic payloads, `assert*` messages, `catch_unwind`, drop during unwinding,
  and `#[should_panic]` matching.

### E. Standard library model and runtime
- One declarative std model with signatures, generic behavior, lowering,
  runtime entry, and tests. `std`/`core`/`alloc` items have synthetic
  `DefId`s; no name-string intercepts scattered across parse/check/mono/lower.
- One runtime source used by both JIT and standalone builds (no duplicate
  string in `src/main.c`).

### F. Lowering
- Dispatch on canonical type IDs and resolved method IDs; split the giant
  methods into per-type-family lowering functions.
- Remove name-prefix checks, string-like/shared-cell/ref-guard name predicates,
  termcolor/iocraft special cases, and stale-binding recovery.

## 3. Phased plan

### Phase 0 - Validation oracle and observability (do first)
1. Add a crate-suite runner (`tools/run_crate_suite.py`) that:
   - runs `cfpkg check --lib` and `cfpkg test --no-run`;
   - lists tests and compares with cargo's `--list` so missing tests are visible;
   - executes each test in its own process in parallel with timeout and records
     `PASS`/`FAIL`/`TIMEOUT`/`SIGNAL`, duration, exit code, and failure
     signature in JSON/ledger files;
   - never stops at the first failure.
2. Fix `cfpkg test`: parallel test execution, integration test targets
   (`tests/*.rs`, `[[test]]`), should-panic only on panic (not signals), and
   readable per-test output.
3. Preserve `panic!`/`assert!`/`assert_eq!`/`assert_ne!` messages and line/file
   information; lower them to readable diagnostics; fix `#[should_panic]` and
   `catch_unwind` behavior.
4. Fix the current micro-suite regression: slice inherent `first`/`last` must win
   over `Iterator::last` (currently `Option<&mut i32>` leaks into `Option<i32>`).
5. Add per-shim usage counting/report (`CFABRIC_RS_STRICT_SHIMS=1` kept as a
   migration tool).

Gate: book 76/76, fixtures 70/70, micro suite all green, simdutf8 runs its 15
tests, crate ledger baseline recorded.

### Phase 1 - Crash and compile blockers that stop suites
1. Propagate a depth budget through `resolve_blanket_assoc_type` and
   `subst_generic_type` (fixes `rand` segfault).
2. Prelude/user namespace separation, scoped enum lookup, and
   `#[non_exhaustive]` enforcement (fixes globset check).
3. Fn-local type scoping (fixes sval/log test build).
4. Missing std surface revealed by tests (`std::thread::Builder::new`,
   `core::ptr::copy_nonoverlapping`, ...).
5. Trait method resolution for `Result<(), Infallible>::result(&())` and
   `GraphemeIndices::size_hint` (quickcheck, unicode-segmentation/memchr/bstr).
6. Drop/unwind/catch_unwind semantics for scopeguard 8/8.

Each item: add a minimal fixture, verify the crate suite advances, keep all
existing suites green.

### Phase 2 - Rebuild type/name/mono foundation
1. Add `DefId`/module ownership and scoped symbol tables; remove global
   by-name lookup and line heuristics.
2. Canonical interned types with dynamic argument lists; replace negative-SID
   placeholders and string-suffix type names.
3. One substitution engine; specialize checked typed templates; delete
   duplicated inference/specialization.
4. Trait/impl resolution by `DefId` with unique-candidate or ambiguity errors;
   remove heuristic scoring and first-match dispatch.

Gate: tier-0 crates green, globset check passes, quickcheck compiles,
aho-corasick 163/163, bstr compiles/tests, compile-time/code-size budgets held.

### Phase 3 - Macro expansion and std model
1. Token-tree macro expansion replacing `expand_macro_rules`, bitflags/include
   text hacks, and crate-specific special cases.
2. Declarative std model replacing scattered parse/check/lower intercepts.
3. Single runtime source shared by JIT and standalone builds; real panic/unwind
   semantics.

Gate: regex-syntax tests, aho-corasick 163/163, scopeguard 8/8, ripgrep build.

### Phase 4 - Lowering cleanup and ripgrep end-to-end
1. Refactor `method()`/`lower_receiver_method()`/`enum_method()`/`path_expr()`
   to dispatch on type/method IDs; remove name-prefix checks and stale-binding
   fallbacks.
2. Fix `__cf_iter_12__for_byte_line_with_terminator` materialization and the
   ripgrep search hang.
3. Support integration test targets and run ripgrep's suite per test in
   parallel; verify CLI behaviors (`--bogus`, `-h`, SIMD runtime reporting).

Gate: tier-0/tier-1 crates green; ripgrep builds and its test suite passes;
performance budgets maintained.


## 5. Progress log (implementation)

Completed foundation work so far:

- **Validation harness**: added `tools/run_crate_suite.py` (parallel per-test
  process runner, timeout, PASS/FAIL/TIMEOUT/SIGNAL ledger, cargo list
  comparison). `cfpkg test` now discovers/builds integration tests
  (`tests/*.rs`, `tests/*/main.rs`), runs tests in parallel on POSIX, and only
  accepts a real non-signal exit for `#[should_panic]`.
- **Diagnostics**: `assert!`, `assert_eq!`, `assert_ne!`, `panic!`, `todo!`
  and `unimplemented!` preserve and print formatted messages with line numbers;
  implicit captures include function parameters; macro hygiene no longer
  rewrites identifiers inside string literals; folded `assert!(false)` remains
  distinct from `panic!`.
- **Name/namespace fixes**: synthetic prelude definitions are no longer
  overwritten by user types; std/core/alloc-qualified paths prefer the prelude;
  check no longer mutates user enums to add missing variants; bare-trait type
  matching is scoped to the current module; fn-local structs get line-aware
  lookup and distinct storage; proc-macro crate imports live in the macro
  namespace.
- **Type/generic fixes**: `std::convert::Infallible` is a prelude enum; all
  matching tuple trait impls are materialized for a concrete tuple type;
  `Borrow`/`BorrowMut` bounds are reflexive; `AsRef`/`AsMut` dispatch covers
  synthetic refs; struct literal inference merges expected annotation args
  with inferred field types; associated-type substitution has a cycle/depth
  bound; mutual recursion crash on `rand_core` is gone.
- **Std/runtime fixes**: slice inherent `first`/`last` beat iterator adapters;
  `core::ptr::{copy,copy_nonoverlapping,write_bytes}` perform real
  memcpy/memmove/memset and are not hidden by a same-named value parameter;
  `std::thread::Builder` new/stack_size/name/spawn is modeled; `Formatter::
  write_str`/`write_char` work; `Vec<u8>` implements `io::Write`; Debug vs
  Display formatting is distinguished and derived Debug type names are
  demangled; function-pointer statics are recorded as symbolic
  `INIT_CORE`/`INIT_EXTERN` initializers and also stored at main entry for
  direct JIT.
- **Current gates**: `tests/frontends/micro/test_microrust.py` 422/430,
  `tests/frontends/rust/test_book.py` 76/76, Rust fixtures 88/88; cfg-if 3/3,
  simdutf8 11/11; aho-corasick 50/163; globset and regex-syntax `check --lib`
  pass. `tools/run_crate_suite.py` records the per-crate ledger.

Next items from Phase 1/2: quickcheck `VecShrinker` generic specialization,
unicode-segmentation `size_hint`, rand_core associated-type inference,
`std::thread`/sval/serde_test test-build blockers, aho packed/panic + NFA
timeouts, scopeguard Drop/catch_unwind, and large-function lowering for
regex-syntax tests.

## 4. Guardrails

- No new `RS_SHIM` or hardcoded crate/type name special case without an ID, a
  documented reason, and a removal condition.
- Every fix adds a minimal fixture and advances at least one crate suite test.
- Never regress book 76, fixtures 70, micro 430, or crate ladders; no new
  compiler crashes, timeouts, or signals.
- Keep parallel compilation and performance budgets from
  `tools/bench_rust_small.py`.
- Remove debug code with hardcoded `/tmp/opencode` paths and dead
  `CF_RUST_DEBUG_*` switches from production paths.
