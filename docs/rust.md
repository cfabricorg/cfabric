# Rust Frontend (`src/frontend/rust/`)

The Rust frontend (`CF_FRONTEND_RUST`) lowers the checked Rust AST directly into CFabric's netlist IR. Files ending in `.rs` and the language names `rust`, `rs`, and `microrust` all use this pipeline. It skips C source generation, preprocessing, and C parsing.

## Quick Start

```sh
./cfabric examples/micro/rust/sum_sq.rs
./cfabric --verilog -o vga_bars.v examples/fpga/mimas_v2/vga_bars.rs
./cfabric --lang=rust bench/rust/micro_grep.rs

make test-rust                          # micro suite + Rust Book regression suite
make test-rust-book                     # Rust Book cases only
python3 tests/frontends/rust/test_book.py --filter ch15 -v
python3 bench/bench_rust_vs_rustc.py
python3 bench/bench_c_vs_rust.py     # C vs Rust four-way example matrix
```

To build and test just the Rust frontend, run `make FRONTENDS=rust test-rust` in a clean checkout. This build excludes the C frontend and legacy micro-language translators.

For fast frontend debugging, use `./cfabric --check-only --diag-format=jsonl file.rs`, `cfpkg check --diag-format=jsonl --stop-after=check`, the shared staged loop `python3 tools/frontend_loop.py diagnose ...`, or the probe-scoped virtual check `tools/rust_virtual_check.py --source <file> --crate-graph <graph> --probe '<fn-or-method specialization>'` (or `./cfabric --virtual-check --probe ...`) to reproduce cross-crate generic specialization failures without lowering the whole graph. The wrapper can delta-reduce single-file failures into regression fixtures with `--emit-fixture DIR`; see [`rust-virtual-check.md`](rust-virtual-check.md) for syntax, provenance, dependency pruning, and limitations. Compare staged-check timings with `python3 tools/bench_frontend_check.py`; add `--recover-check --max-errors=N` to collect independent top-level function/constant errors, `--filter-file`/`--filter-unit`/`--filter-symbol` to narrow check/borrow/fold work, or `--trace-resolution` (with optional `CF_TRACE_RESOLUTION_MATCH=<substr>`) to inspect method/function/field resolution, generic-impl bounds/candidates, and checker/lowering autoderef decisions. See [`frontend-development.md`](frontend-development.md) for the shared contract and [`frontend-debugging-cookbook.md`](frontend-debugging-cookbook.md) for step-by-step Rust/cfpkg debugging recipes and trace interpretation.

## Specification Conformance

[`lccc-project/rust-spec-conformance`](https://github.com/lccc-project/rust-spec-conformance)
measures the frontend against the Rust Reference (the basis of the Rust
Specification). The suite is pinned at `b7179cb` (2025-07-23) and fetched into
the gitignored `build/rust-spec-conformance`; every suite file becomes a
`[[bin]]` target of a generated `cfabric.toml`, so cfpkg is the runner:

```sh
make fetch-rust-spec   # clone the pinned revision (network)
make test-rust-spec    # run every suite file through cfpkg
```

`run-pass` / `run-fail` files go through `cfpkg test` (one process per
`#[test]`, `#[should_panic]` aware); `compile-only` / `compile-fail` files go
through `cfpkg check`. Results are per file, matching the suite's own metric.

Current result: **50/50 active files pass** (5 files are `//@ skip`).

| Category | Passing |
| :--- | ---: |
| `run-pass` | 22/22 |
| `run-fail` | 1/1 |
| `compile-only` | 14/14 |
| `compile-fail` | 13/13 |

### ctrs

[`brson/ctrs`](https://github.com/brson/ctrs) ("Conformance Tests for Rust")
is a much larger corpus of 2015-era Rust tests (3149 single-file programs
grouped by version and source: `run-pass`, `doc`, `doc-core`, `doc-std`,
`doc-collections`, `rust-by-example`, `rust-rosetta`, `pretty`,
`too-many-lists`). It is pinned at `cd0a46b` and fetched into the gitignored
`build/ctrs-conformance`:

```sh
make fetch-ctrs                  # clone the pinned revision (network)
make test-ctrs-run-pass          # capped 1.1.0/run-pass sample (CTRS_LIMIT=500)
make test-ctrs CTRS_ARGS="--version 1.1.0 --group run-pass --limit 50 -v"
```

`tests/frontends/rust/run_ctrs.py` mirrors the corpus's own `run.py`: each
selected file becomes a `[[bin]]` target of a generated `cfabric.toml` at the
checkout root (`build = false`, because the corpus ships its own `build.rs`),
then `cfpkg run` must exit 0. Files with `// ctrs-test-only` go through
`cfpkg test`; `// ctrs-broken` files are skipped. `--version`, `--group`,
`--name` (substring), and `--limit` select a subset, and every run writes
`build/ctrs-report.json` with the per-file result plus a normalized failure
signature, so progress is comparable between runs. `--min-pass N` turns the
pass count into a gate.

Current baseline (first 500 files of `1.1.0/run-pass`, in sorted order):
**500/500**; the full 1269 selected files of
`1.1.0/run-pass` score **1267/1269** (2 failures at the last full
measure, `build/ctrs-full-1267.json`; mostly runtime
assertion failures plus a few crashes and missing-std-surface errors;
the 2 remaining failures are `issue-2895`/`type-sizes`, whose
expectations are 2015-era layouts that modern rustc also diverges
from, accepted under the modern-layout target).
This corpus is not a target to pass
completely - many tests exercise std APIs or pre-1.0 syntax the frontend
does not implement on purpose. The value is in the repeating causes; the
top signatures are runtime assertion failures, crashes
(`exit 139`/`132`/`134`), and missing std surface.

Known gaps surfaced by ctrs, in rough order of impact:

- `String` carries an explicit stored length; embedded NULs survive
  `String::from`, slicing, `len`, byte access, and formatted output. Output is
  written by byte length rather than `%s`, so NUL bytes are preserved.
- `String::from_utf8`, `str::from_utf8`, `String::from_utf8_unchecked`,
  `String::from_utf8_lossy`, and `OsString::to_string_lossy` use a shared
  runtime UTF-8 validator; `Utf8Error` exposes `valid_up_to`/`error_len`, and
  `FromUtf8Error` preserves bytes for `as_bytes`/`into_bytes`/`utf8_error`.
- `std::env::vars`/`vars_os` iteration, `var_os` with a distinct `OsString`
  type, `OsString::to_string_lossy`, fully-qualified std type paths such as
  `std::collections::HashMap::<K, V>::new()`, `Path`/`PathBuf` path
  manipulation helpers, and `std::process::Command` output capture now work
  and are checked against rustc in the oracle suite.
- `BTreeMap` uses runtime ordering modes so debug, ordinal access, and
  `iter`/`keys`/`values`/`into_iter` sort string, scalar integer, scalar
  aggregate, and custom `Ord` key types like rustc; bounded/unbounded ranges,
  `first_key_value`/`last_key_value`, `retain`, and `into_keys`/`into_values`
  are supported. Generic key comparator impls remain partial.
- Generic `Deref<Target = U>` method forwarding works for common wrapper
  targets such as `Vec` and `String`; general associated-type projections and
  HRTB trait-object dispatch remain incomplete.
- DST pointers to structs with `[T]`/`str` trailing fields are modeled as fat
  pointers, including array-to-slice unsizing (`&Wrap<[i32; 3]>` to
  `&Wrap<[i32]>`, `Box::new` to `Box<Wrap<[i32]>>`) and dynamic
  `size_of_val`/`align_of_val`; other unsized trailing-field shapes remain
  partial.

## Rust Book Regression Suite

`tests/frontends/rust/test_book.py` is the executable checklist derived from
*The Rust Programming Language* (Rust 1.65 book), covering Chapters 3–19 and
Appendix C. Each case is either a `run-pass` program, a `run-pass` program
with an expected `stdout`, or a `compile-fail` program (a non-zero exit with an
optional `fail_contains` diagnostic substring). Cases are tagged by chapter
and can be selected with `--filter`; the runner treats unexpected passes of an
`xfail` case as a failure so fixed gaps cannot silently regress.

Current status: **76/76 cases pass, 0 xfailed, 0 xpassed, 0 failed**.
The companion Rust micro suite (`tests/frontends/micro/test_microrust.py`,
Tiers 1–22) remains green. `make test-rust` runs both suites, while
`make test-rust-book` runs only the book suite.

| Chapter(s) | Book focus exercised by the suite |
| :--- | :--- |
| Ch3–Ch7 | Control flow, `if` expressions, tuples/arrays, Unicode `char`, ownership/move/clone, reference and slice rules, dangling-reference rejection, structs/methods/update syntax, enums and `match`, modules, `pub use`, block-scoped/glob/super imports, imported tuple-variant constructors |
| Ch8 | `Vec`, `String` push/format/add, `chars` and UTF-8 slicing, embedded-NUL slices, `HashMap` lookup/insert/len, entry API (`entry().or_insert()`), indexing, and `Debug` formatting |
| Ch9 | `Result`/`Option` error propagation with `?`, custom errors, `main() -> Result`, `Box<dyn Error>`, and `std::fs::read_to_string` error handling |
| Ch10–Ch12 | Generic functions/types, trait bounds, associated types, lifetime elision/rejection, HRTB and generic `Deref`, `#[test]` metadata, env args, process exit/stderr, and `stdin().read_line()` |
| Ch13 | Capturing and `move` closures, `Fn`-bounded and `impl Fn(...) -> ...` returns, custom `Iterator`, and `filter`/`map`/`sum`/`collect`/`zip`/`chain`/`take`/`skip` adaptors |
| Ch15 | `Box` recursion and `Drop`, `Rc` clone/strong count/recursive enums, `Weak::downgrade`/`upgrade`, `RefCell` interior mutation and double-borrow rejection, `Mutex` locking, `Arc<Mutex<_>>`, and custom `Deref` (`&*x`) lowering |
| Ch16 | `thread::spawn` + `join`, `mpsc::channel()` / `channel::<T>()` send/recv, `Arc<Mutex<_>>`, and `Send` rejection for moved `Rc` captures |
| Ch17 | `Box<dyn Trait>` dispatch, `Box<Self>` → `Box<dyn State>` coercion in trait default methods, and the state pattern through `Option<Box<dyn State>>` |
| Ch18 | Struct/tuple/slice patterns with `..` rest, `if let` chains and `let else`, match guards/ranges/`@` bindings, and `_` not moving its subject |
| Ch19 + AppC | Raw pointers/`unsafe`, operator overloading and default type parameters, multi-arm/repetition `macro_rules!`, function pointers and type aliases, trait method disambiguation, `Box<[T]>` indexing, blanket trait impls, and derivable traits |

## Book Feature Implementation Notes

The book sweep fixed several interactions that span parsing, type checking,
and lowering. These notes document the intended invariants for future work.

### Smart-pointer and interior-mutability cells

`Rc<T>`, `Weak<T>`, `RefCell<T>`, and `Mutex<T>` keep real wrapper types and
allocate a heap cell instead of erasing the pointer. The cell layout shared by
the lowerer (`lower_shared_*` in `lower_expr.inc`) is:

- the inner value at offset `0`;
- metadata at `meta = align8(max(layout(T).size, 8))`;
- for `Rc`/`Weak`: strong count at `meta`, weak count at `meta + 8`;
- for `RefCell`/`Mutex` and related cells: bookkeeping at `meta` (for
  `RefCell`, a mutable-borrow flag).

`Rc::clone` shares the cell and increments the strong count;
`Rc::downgrade` increments the weak count; `Weak::upgrade` yields
`Some(Rc)` only when the strong count is non-zero and increments it when
successful; `Rc::strong_count`/`weak_count` read the metadata. `RefCell` and
`Mutex` constructors allocate the same kind of inner-value cell, and
`borrow()`, `borrow_mut()`, and `lock()` return a pointer directly to the inner
value so existing place, field, index, and deref lowering works unchanged.
`Arc<T>` stays a transparent wrapper for layout compatibility (for example
`Arc<Box<dyn Fn>>`); shared identity for `Arc<Mutex<T>>` comes from the inner
`Mutex` cell copied across clones.

`RefCell::borrow_mut()` sets the cell's mutable-borrow flag. If the expression
is the root initializer of a `let` binding, the flag stays set for the guard's
lifetime, so a second overlapping `borrow_mut()` reaches the runtime failure
path. Temporary borrows used directly as receivers (for example
`c.borrow_mut().push(x)`) clear the flag after producing the inner pointer, so
sequential statements are accepted. Interior borrows remain a runtime guard,
not a compile-time borrow-checker proof.

### Deferred threads, channels, and `Send`

The execution model is single-threaded but preserves the observable semantics
of the book examples:

- `thread::spawn` stages the closure invocation and `JoinHandle::join()`
  replays it under the panic guard, returning `Ok(value)` or `Err(...)`.
- `mpsc::channel()` (and turbofish/path-qualified forms) share a queue between
  `Sender<T>` and `Receiver<T>`; `recv()` replays pending spawned closures
  before reporting an empty queue.
- `thread::spawn` checks moved closure captures after capture types are
  patched. Capturing the `Rc` wrapper is rejected with
  `` `Rc` cannot be sent between threads safely ``. This is a targeted Send
  check for wrapper captures, not a general auto-trait solver.

### Trait method identity and disambiguation

`RsFn` records whether a function is an impl method and, for trait impls, its
trait identity (`is_impl_method`, `impl_trait_name`, `impl_trait_len`).
When multiple methods would otherwise share the plain mangled
`Type__method` name:

- an inherent `impl Type` method keeps the plain `Type__method` name;
- colliding trait impl methods receive a trait-qualified name such as
  `Human__Pilot__fly` or `Human__Wizard__fly` (an earlier trait impl is
  renamed if the inherent method is parsed later);
- explicit `Trait::method(receiver, ...)` calls resolve through the recorded
  trait identity and receiver type;
- method syntax `value.method()` prefers the inherent plain name, while dyn
  trait dispatch continues to use the concrete impl body.

This keeps existing single-trait method mangling compatible and fixes the
Rust Book case where `Pilot::fly(&p)`, `Wizard::fly(&p)`, and `p.fly()` all
return different strings.

### Custom `Deref`, wrappers, and `Box<Self>`

For a user `Deref` impl, unary `*x` is desugared into a `deref` call. The
checker refines the result type by dereferencing the returned pointer, and the
lowerer returns the deref pointer directly instead of borrowing it into an
extra pointer slot; this makes `&*x` reborrow the target value (e.g.
`assert_eq!(&*x, "hi")`). Method calls through references to smart-pointer
wrappers (such as `&Box<dyn State>` produced by
`Option::as_ref().unwrap()`) dereference the wrapper frame before dyn
dispatch. Trait default methods returning `Box<Self>` are coerced to
`Box<dyn Trait>` for state-pattern dispatch.

### Standard library and runtime helpers

Book examples added focused std-surface lowering rather than a general std
implementation:

- `std::fs::read_to_string(path)` is parsed as the synthetic
  `__cf_fs_read_to_string` call and lowered to the runtime helper
  `cf_rust_fs_read_file`.
- `io::stdin().read_line(&mut s)` lowers to `cf_rust_read_line`.
- `String::trim()`, `trim_start()`, and `trim_end()` lower to
  `cf_rust_str_trim`, which trims Unicode whitespace for both `String` and
  `&str` receivers.
- `HashMap` supports `get`/`insert`/`len`, `entry(key).or_insert(value)`,
  indexing, and compact `Debug` output (`{...}`).
- `String::chars`, UTF-8 slicing, `lines`, `split_whitespace()`,
  `split`/`rsplit`/`splitn`/`rsplitn`, `split_terminator`/`rsplit_terminator`,
  `split_inclusive`, and `split_once`/`rsplit_once` iteration/indexing are
  modeled for book idioms; iterator adaptors include `map`, `filter`,
  `copied`, `rev`, `step_by`, `zip`, `chain`, `take`, `skip`, `find_map`,
  `min_by_key`/`max_by_key`, `reduce`, `sum`, and `collect`, and slice/array
  `windows`/`chunks`/`chunks_exact`/`rchunks`/`chunks_mut`/`rchunks_exact`
  yield real slice iterators with reverse support; slice/array/Vec `sort_by`
  and `sort_by_key` accept comparator/key closures. String helpers
  (`find`/`rfind`, `strip_prefix`, `replace`, case conversion, pattern
  trimming, `repeat`, char-pattern variants, `get` ranges, and
  `chars().collect::<String>()`) follow rustc UTF-8/byte semantics;
  `char_indices` items currently expose character code points as `u32`. Common numeric/char predicates (`is_ascii_*`, `is_digit`,
  `to_digit`, ASCII case conversion, `len_utf8`/`len_utf16`) and format
  width/alignment/fill/zero-padding, sign flags, and float precision
  (`{:04}`, `{:>4}`, `{:^6}`, `{:*>5}`, `{:+.2}`, `{:.2}`) are supported.
  `Option`/`Result` `map_or_else` and map `remove_entry` are covered.

The three new `cf_rust_*` helpers are mirrored in the embedded native runtime
in `src/main.c`, pre-bound in `src/runtime.c`, and listed as Rust runtime
intrinsics in `tests/integration/test_ffi_surface.py`.

### Pattern and iterator lowerer fixes

- `..` rest markers in tuple and slice patterns are skipped during the
  precheck walk and mapped to the trailing elements after the rest position.
- Matching `_` against a payload does not move the matched value, so the
  subject remains usable afterward.
- `RS_ITER_ZIP` was added to iterator state lowering alongside `chain`,
  `take`, `skip`, and `split_whitespace` index/len handling; `chain` accepts a
  slice as its second operand and `skip` advances the correct number of items.
- `impl Fn(...) -> Ret` in return/type position parses as a `dyn Fn` signature
  and closures returning captured `impl Fn` values forward their captures.

## Testing harness

`tests/frontends/rust/test_book.py`, `run_spec.py` and `run_ctrs.py` remain
the broad language corpora. `tools/rust-harness/` adds snapshot, inline and
property suites driven through cfpkg:

```sh
cfpkg task rust-snap       # full diagnostic stderr snapshots (insta)
cfpkg task rust-inline     # AST snapshots (expect-test)
cfpkg task rust-proptest   # generated programs, determinism, type errors
cfpkg task cfpkg-snap      # cfpkg CLI/manifest/import snapshots
cfpkg task rust-oracle     # cfabric vs rustc differential validation
cfpkg task cfpkg-oracle    # cfpkg vs Cargo feature/metadata/test comparison
cfpkg task rust-feedback   # fast snapshot/proptest/oracle gate
cfpkg task rust-harness    # all of the above plus cfpkg slow suites
```

Cargo and rustc are intentionally required for validation: Cargo builds the
harness crates and serves as cfpkg's package/build oracle, and rustc is the
reference compiler used to compare cfabric acceptance, rejection and runtime
output.

Set `CF_RUST_DUMP_AST=1` to print the parsed AST to stdout before lowering.
Current harness fixtures under `tools/rust-harness/cases/diagnostics/` cover
the compile-fail book cases. `cases/known_gaps/` records a discovered gap:
a `RefCell::borrow_mut` double borrow is guarded at runtime rather than by the
compile-time borrow checker (the book suite exercises the non-zero-exit
behavior). The harness also caught missing `let` annotation and boolean
binary-operand type checks, which are now diagnosed.

## Library metadata artifacts

Rust library objects emitted with `cfabric -c -o lib.o` include a deterministic
`lib.o.cfrmeta` sidecar (`cfrmeta 1`, crate name, target arch, sorted active cfg
list, function count). cfpkg validates the sidecar when building or reusing
library objects and installs both files with `cfpkg install --lib`.

## Architecture

The type checker resolves each variable to a lexical binding, each field to an index, and each user call to a concrete function. The borrow checker tracks initialization and moves by binding. Lowering uses these annotations to keep immutable scalars on wires, allocate slots for mutable values, and run `Drop` only for live owners at scope exits.

The lowerer declares all function signatures before emitting bodies, so forward calls and recursion share the same calling convention. Slices use an address and length. Multiword results use caller-owned storage. The shared optimizer and backends consume the resulting netlist directly.

| File | Role |
| :--- | :--- |
| `src/frontend/rust/internal.h` | Shared token, span, AST, type, and module structs |
| `src/frontend/rust/lex.c` | Tokenizer with line/column spans, nested comments, numeric/byte-string literals |
| `src/frontend/rust/ast.c` | Arena allocator, struct/enum/const/trait/tuple/slice interning, `rs_ast_dump()` |
| `src/frontend/rust/parse.c` | Recursive-descent parser with precedence climbing and HLS attributes |
| `src/frontend/rust/mono.c` | Generic function monomorphization (`fn max_of<T>(...)` → `max_of__i32`) |
| `src/frontend/rust/check.c` | Scopes, shadowing, type inference, arity, trait impl completeness, field/index checks |
| `src/frontend/rust/borrow.c` | Branch-sensitive init analysis, delayed immutable init, use after move, `&mut self` checks |
| `src/frontend/rust/fold.c` | Shadow-aware `const` propagation and constant folding |
| `src/frontend/rust/lower.c` | Data layout, bindings, statements, control flow, and netlist construction |
| `src/frontend/rust/lower_expr.inc` | Expressions, matches, smart-pointer wrappers, iterator adaptors, and slice operations |
| `src/frontend/rust/lower_iter.inc` | Iterator state machines, adaptor indexing, and slice-scan helpers |
| `src/frontend/rust/lower_vec.inc` | `Vec`/`VecDeque` container helpers, element push/clone/drop, and borrowable buffers |
| `src/frontend/rust/lower_numeric.inc` | Width conversions, arithmetic, integer methods, and wrapper/dyn coercions |
| `src/frontend/rust/lower_calls.inc` | Signatures, calls, closures, HLS attributes and helpers, returns, and cleanup |
| `src/frontend/rust/core_prelude.inc` | Synthetic `core`/`std` prelude items and generic container declarations |
| `src/frontend/rust/parse_modules.inc` | Module graph loading, `use` imports, visibility, and path resolution |
| `src/frontend/rust/rust.c` | `rust_compile_pipeline()` runs frontend passes and hands the IR to `cf_codegen()` |

## Supported Subset

- **Types**: `i8`–`i64`, `u8`–`u64`, `isize`, `usize`, `i128` / `u128` (two 64-bit wires), `f32`, `f64`, `bool`, `()`, `type` aliases, `char` literals (`'a'`, `'\n'`, `'\x41'`), fixed arrays `[T; N]` (with literal pool storage for immutable integer tables), immutable & mutable slices `&[T]` / `&mut [T]` (with sub-slicing `&arr[lo..hi]`, `&mut arr[lo..hi]`, `.len()`, `.is_empty()`, `.swap(i, j)`, `.first()`, `.last()`, `.as_ptr()`, `.as_mut_ptr()`), raw pointers `*const T` / `*mut T` (deref read/write, `.add(n)`, `.offset(n)`, `size_of::<T>()`), tuples `(T0, T1, ...)`, structs (with shorthand `Point { x, y }` and update `..p`), C-style enums, and single-payload tagged enums.
- **Control flow**: `if`/`else if`/`else` (statement & value), `if let`, `while`, `while let`, `for i in a..b` / `a..=b`, `for x in slice`, `loop` (including `let x = loop { break v; };`), labeled loops (`'outer:`), `break`/`continue`, `return`, `unsafe { }`, implicit tail expressions, tuple destructuring `let (a, mut b) = ...;`, and exhaustive `match` (literals, `|`, `..=`, `_`, payload destructuring, tuple patterns `(a, b)`, and `if` match guards).
- **Modules & crates**: hierarchical file modules (`foo.rs`, `foo/mod.rs`, nested directories), inline `mod`, `use` imports (aliases, groups, globs, `crate::`/`self::`/`super::`, external crate names), `pub` / `pub(crate)` visibility, `[pub] extern crate core` / opt-in `alloc` (rejected under `--verilog`), `#[cfg]` skipping for `extern` / `macro_rules!` / `union`, no-op outer attributes (`doc`, `inline`, `allow`, `warn`, `deny`, `forbid`, `must_use`, `cold`, `track_caller`, `cfg_attr`, `deprecated`), and multi-crate compilation through `--crate-graph <file>` (`root`, `crate`, and `dep` lines).
- **Virtual `core` & opt-in `alloc` (Tiers 26 & 30)**: `src/frontend/rust/core_prelude.inc` lowers `core::mem::{size_of, align_of, needs_drop, replace, swap, forget}`, `core::ptr::{null, null_mut, read, write}`, `core::cmp::{min, max}`, and `core::marker::PhantomData` directly to HLS-safe AST nodes. Non-HLS builds also support `alloc::alloc::{alloc_bytes, realloc_bytes, dealloc_bytes}` backed by `malloc`/`realloc`/`free` for user-defined heap containers with move-aware LIFO `Drop` (rejected under `--verilog`).
- **Associated types, operator traits & patterns (Tiers 27–29)**: `trait` associated types (`type Item;`) and constants (`const N: T;`), `impl` bindings (`type Item = T;`, `Self::Item`), struct operator trait desugaring (`Add`/`Sub`/`Mul`/`Div`/`Rem`/`Neg`/`Index`/`Deref`), and exact-length array/slice `match` patterns alongside `|` or-patterns and `..=` range patterns.
- **Generic `impl`s, auto-deref, closures & `tinyvec` support (Tiers 49–135)**: on-demand instantiation of inherent and trait generic `impl<T> Type<T>` blocks (including `Default`, `Deref`, `DerefMut`), array and slice generic metadata (`A::CAPACITY`, `A::Item`, `A::default()`, `&'a mut [T]` `elem_type_param`) preserved through structs, params, and enum variants, auto-deref on receivers/indexing/index-assignment via `deref_mut`/`deref` (preferring `deref` for read indexing), zero-cost monomorphization of inline closures (`||`, `|...|`, `move`, `&`/`&mut` param patterns) with trailing capture forwarding through both free and method calls, extended slice methods (`.as_slice()`/`.as_slice_mut()`, `.iter()`/`.iter_mut()`, `.map()`, `.for_each()`, `.get()`/`.get_mut()`, `.split_at()`/`.split_at_mut()`, `.drain()`, `.rotate_left()`/`.rotate_right()`, `.copy_from_slice()`/`.clone_from_slice()`/`.swap_with_slice()`), element-wise slice/array `==` and `!=`, empty slice `[]` coercion, `RS_UN_DEREF` on `RS_TY_SLICE`, unconditional block expression lowering, integer `.checked_add`/`.checked_sub`/`.checked_mul`/`.checked_div`/`.clone()`/`.try_into()` and enum `.expect()`, primitive `::MIN`/`::MAX`, bare `align_of`/`needs_drop`/`replace`/`drop`, value-form `core::mem::take`, bare `Some`/`None`/`Ok`/`Err` patterns and constructors, `&mut T` parameter reborrowing, `&slice[i]`/`&mut slice[i]` address-taking in direct IR, `array_vec!()` macro lowering, bare `..` `RangeFull` parsing, `#[should_panic]` / `#[ignore]` attributes (with `#[should_panic]` verified end-to-end across `--rust-test` and `cfpkg test`), and let-binding/constructor-arg generic struct inference. Verified against unmodified `Lokathor/tinyvec` v1.13.3: `cfpkg check`, `cfpkg check --features alloc`, a native arm64 smoke binary exercising `ArrayVec::<[i32; 4]>` (`new`, `push`, `len`, indexing, `pop().unwrap()`, `swap_remove`, `insert`, `remove`, `truncate`, `resize`, `clear`, `is_empty`), and **`cfpkg test` (7/7 default-feature unit tests passing, including `#[should_panic]`)** all run cleanly with exit code `0`.
- **Conditional compilation & tests**: `#[cfg(feature = "name")]` (with `not`, `all`, `any`, and `test`), `--cfg <name[=value]>` on the cfabric CLI, and `#[test]` functions. `cfabric --rust-test` emits a small test entry point (`--list` or a test name) that `cfpkg test` uses to run each test in its own process.
- **Book-era smart pointers and std surface**: real heap-cell `Rc`/`Weak` counts (clone/downgrade/upgrade/strong_count/weak_count), `RefCell` interior mutability with runtime mutable-borrow checks, `Mutex` locking and `Arc<Mutex<T>>`, custom `Deref` expression lowering, `thread::spawn`/`JoinHandle`, `mpsc` channels, `Send` rejection for moved `Rc` captures, `Box<Self>` → `Box<dyn Trait>` coercion, `HashMap` entry/indexing/debug support, `String::trim*`, `fs::read_to_string`, `stdin().read_line()`, `impl Fn(...) -> ...` return types, iterator `zip`/`chain`/`take`/`skip`/`split_whitespace` support, and trait method disambiguation.
- **Compile-time environment**: `env!("NAME")` expands to the named process environment value (compile error if unset); `option_env!("NAME")` produces `Option<&str>` (`Some(value)` or `None`). Variables read by either macro are reported to cfpkg for fingerprint tracking.
- **Items & abstractions**: `fn`, `const fn`, generic `fn<T>` / `fn<T: Trait>` (with instantiation-time trait-bound checking and `where T: Trait` clauses), generic `struct<T>` / `struct<T, const N: usize>` / `enum<T>` (with turbofish `Opt::<i32>::Some(x)` and concrete `impl Opt<i32>`), `Self` type inside `impl`, associated constants (`impl T { const C: i32 = ...; }`), built-in `Option<T>` / `Result<T, E>` prelude (with `.is_some()` / `.is_none()` / `.is_ok()` / `.is_err()` / `.unwrap()` / `.unwrap_or(d)`), endian conversions (`u32`/`u64::from_le_bytes`, `from_be_bytes`, `.to_le_bytes()`, `.to_be_bytes()`, with single-use `[u8; 4/8]` SROA forwarding), integer methods (`.wrapping_add` / `.wrapping_sub` / `.wrapping_mul` / `.wrapping_neg` / `.saturating_add` / `.saturating_sub` / `.rotate_left` / `.rotate_right` / `.swap_bytes` / `.abs` / `.clamp` / `.count_ones` / `.leading_zeros` / `.trailing_zeros` / `.min` / `.max`), `const`, `static`, `struct`, `enum`, `trait`, `impl` / `impl Trait for Type` (`self`, `&self`, `&mut self`), `pub`, inline `mod` / multi-file `mod foo;` / `use`, capturing & non-capturing closures (`let f = |a: i32| a + bias;`), `?` early-return propagation on tagged enums, `print!`, `println!`, `matches!`, `assert!`, `assert_eq!`, `assert_ne!`, byte literals `b'a'`, and byte-string literals `b"..."`.
- **Ownership / safety**: Lexical scoping & shadowing, `mut` tracking, delayed single-assignment immutable `let`, branch-sensitive uninitialized-read checks, use after move for non-Copy structs, `&mut self` mutability enforcement, `&mut self` receiver/argument aliasing checks, and deterministic move-aware LIFO `Drop` / RAII destructors.
- **HLS directives**: `#[hw]`, `#[pipeline]`, `#[unroll]`, `#[stream]`, and `cf_q8_8_mul` / `cf_q16_16_mul` / `cf_q15_sat_add`.

## Historical benchmark vs. `rustc 1.100.1`

The following measurements and optimization notes describe the former C99 emitter. Run `python3 bench/bench_rust_vs_rustc.py` to measure the current pipeline.

The five flagship C examples in `examples/c/` also have line-for-line Rust ports in `bench/rust/` (`raytracer`, `sort_merge`, `sort_quick`, `sudoku`, `sudoku_dlx`) and a four-way C-vs-Rust matrix (CFabric C, Clang `-O3` C, CFabric Rust, `rustc -O`): see [`performance.md` §5.7](performance.md#57-c-vs-rust-the-same-five-examples).

All 15 unmodified zero-crate workloads in `bench/rust/` produced byte-for-byte identical stdout across `cfabric` JIT, `cfabric -o`, `rustc -C opt-level=0`, and `rustc -O` (`-C overflow-checks=no`) on Apple Silicon (warmed-up median of 5 runs):

| Workload | Output | `cfabric` compile | `rustc -O` compile | `cfabric` run | `rustc -O` run | Ratio (`cf/rsO`) | `cf` / `rsO` bin |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| `crc32.rs` | `2611773908` | 5.4 ms | 102.3 ms | 11.6 ms | 7.8 ms | 1.49× | 48 KB / 426 KB |
| `chacha20.rs` | `2260440712` | 6.5 ms | 109.1 ms | 49.4 ms | 27.2 ms | 1.82× | 48 KB / 426 KB |
| `bf.rs` | `22000` | 5.3 ms | 106.5 ms | 5.8 ms | 7.2 ms | 0.81× | 48 KB / 426 KB |
| `fnv1a.rs` | `2128` | 6.4 ms | 104.6 ms | 2.9 ms | 7.3 ms | 0.40× | 48 KB / 426 KB |
| `adler32.rs` | `14416` | 6.5 ms | 104.0 ms | 3.9 ms | 7.2 ms | 0.54× | 48 KB / 426 KB |
| `sha256.rs` | `451577199` | 6.5 ms | 116.6 ms | 24.4 ms | 22.0 ms | 1.11× | 48 KB / 426 KB |
| `micro_grep.rs` | `10000` | 5.4 ms | 102.9 ms | 6.0 ms | 6.7 ms | 0.91× | 48 KB / 426 KB |
| `lz77_mini.rs` | `9275000` | 6.9 ms | 106.5 ms | 6.3 ms | 7.4 ms | 0.85× | 48 KB / 426 KB |
| `base64.rs` | `3713215344` | 6.4 ms | 104.3 ms | 6.3 ms | 6.7 ms | 0.93× | 48 KB / 426 KB |
| `md5.rs` | `3147008614` | 6.3 ms | 113.0 ms | 10.7 ms | 9.9 ms | 1.08× | 48 KB / 426 KB |
| `quicksort.rs` | `1918917466` | 5.6 ms | 107.1 ms | 10.2 ms | 10.6 ms | 0.96× | 48 KB / 426 KB |
| `le_codec.rs` | `1712029248` | 6.0 ms | 106.0 ms | 8.7 ms | 6.5 ms | 1.34× | 48 KB / 426 KB |
| `siphash.rs` | `3408277992` | 6.8 ms | 115.9 ms | 7.0 ms | 8.4 ms | 0.83× | 48 KB / 426 KB |
| `poly1305.rs` | `178284247` | 6.4 ms | 117.6 ms | 6.3 ms | 7.4 ms | 0.86× | 48 KB / 426 KB |
| `xoshiro256.rs` | `121605176` | 6.1 ms | 105.7 ms | 5.9 ms | 8.7 ms | 0.68× | 48 KB / 426 KB |

### Optimization Notes

- **`bswap32`/`bswap64` `rev` fix** (`src/arch/bitstream_arm64.c`): `arm64_match_bswap32_term` and `arm64_match_bswap64_term` previously compared `OP_CONST`'s pool index (`n->imm`) instead of `g_cf.consts[n->imm]` and missed `OP_AND_IMM`. Fixed via `arm64_const_eq()` / `arm64_and_mask_eq()` and added `arm64_skip_bswap_tree()` so dead intermediate shift/mask/or nodes are skipped (`le_codec.rs` `val.swap_bytes()` collapsed from 10 instructions to 1 `rev w9, w1`).

- **Self-contained executables for Rust** (`hosted_image_language()` in `src/main.c`): adding `CF_LANG_RUST` alongside `CF_LANG_C` bypasses external `clang` / `ld64` / `codesign` and uses CFabric's built-in Mach-O/ELF emitter + ad-hoc `mx_codesign`, cutting `-o` compile time from **`43–48 ms` → `5.4–6.5 ms`** (**~8× faster**, **18–21× faster than `rustc -O`**).
- **`crc32.rs` (`1.87×`, `8.7 ms`)**: `c5b12c8b` extended `pass_loop_unroll` in `src/ir/opt_unroll.inc` to handle `OP_BR_CMP_IMM`, `CC_LO`/`CC_HS`, `OP_UXTW` `u32` counters, and bottom-tested `OP_FFLOP_RD` latches (**−26%** from `11.6 ms`).

- **`siphash.rs` (`0.83×`), `poly1305.rs` (`1.03×`), `xoshiro256.rs` (`0.90×`)** were closed in `c08da8f5` by iterating `pass_sroa` up to 4 times in `src/ir/opt.c` and bumping the `cf_batches_object_ir()` `OP_MEM_BLOCK` threshold from `> 4` to `> 64` bytes in `src/frontend/c/c_synth_expr.inc` and `src/frontend/c/c_synth_init.inc` (un-blocking SROA in `-o` binaries on ARM64).
- **Local dead-`OP_FFLOP_WR` elimination** in `pass_dce` (`src/ir/opt.c`) removes unconditionally overwritten Flip-Flop slot writes within a basic block (no intervening `OP_FFLOP_RD`, branch, label, or call). This also shrunk generated FPGA Verilog by 27% on `rs_sum_sq`/`py_sum_sq`/`d_sum_sq`/`mojo_sum_sq` (`3987B` → `2904B`).
- **`chacha20.rs` (`1.81×`)**: do *not* promote `s[16]` ahead of `Quarter q` (spills `q` from `x2..x5` to the stack and regresses badly).
- **`crc32.rs` (`2.54×`)**: inner loop is already a 9-instruction branchless `csel` loop; `rustc -O` wins by unrolling the 8-iteration bit loop.
- **`le_codec.rs` (`1.94×`)**: contiguous 4-byte/8-byte LE/BE loads are fused into unaligned `ldr` (+ `rev`); remaining gap is shared C/IR/ARM64 backend overhead.
- **SROA register-pool budget**: `pass_sroa` uses a per-pass cap (`sroa_int_bud`/`sroa_fp_bud` in `src/ir/opt_sroa.inc`). Subtracting *all* live `OP_FFLOP_RD`/`OP_FFLOP_WR` slots regresses `siphash24` (`promoted=0`) because it already has ≥6 live locals before SROA runs; any future cumulative cap should track only *SROA-added live* slots.

## Limitations

Crates.io sparse-index fetching and `.crate` downloads are handled by cfpkg (offline caches remain supported via `CFPKG_OFFLINE=1`); full `std`, lifetimes/NLL, and `dyn Trait` coverage remains partial. Module files follow `foo.rs` / `foo/mod.rs` with nested directories, and the crate graph mode expects a line-oriented file (`root <crate>`, `crate <name> <path>`, `dep <from> <to>`); cfabric libraries have no standalone artifact yet (libraries compile as part of a dependent binary/single TU).

Book-suite implementation limits:

- `Rc`/`Weak` counts model clone, downgrade, upgrade, and count queries, but
  decrement-on-drop, deallocation, and cycle collection are not fully
  tracked. `Arc` is intentionally transparent rather than a true atomic
  reference count; shared `Arc<Mutex<T>>` state relies on the inner `Mutex`
  cell handle.
- `RefCell::borrow_mut()` overlap detection is a runtime cell flag with
  statement-temporary vs. `let`-guard release rules; it is not integrated with
  the compile-time borrow checker. `Mutex` and channels use the cooperative
  single-threaded model rather than host threads.
- Trait method disambiguation covers inherited/inherent collisions and
  explicit `Trait::method` dispatch, but generic/blanket dispatch, all
  associated-type projections, and arbitrary UFCS/HRTB cases remain partial.
- HashMap `Debug` output is compact (`{...}`); BTreeMap `Debug`/ordinal access,
  ranges, and map iterator methods use sorted runtime key ordering for
  strings, scalar integers/aggregates, and concrete custom `Ord` methods.
  Generic comparator impls remain partial.
- `fs::read_to_string`/`read`/`write`/`remove_file`, `stdin().read_line()`,
  `Path`/`PathBuf` operations (`new`/`from`/`push`/`pop`/`join`/`display`/
  `as_path`/`file_name`/`extension`/`parent`/`with_extension`/`set_extension`/
  `is_absolute`/`is_relative`/`has_root`/`set_file_name`/`to_path_buf`/existence
  checks), and `String::trim*` are
  targeted intrinsics; path component iteration and OS-string path variants
  remain partial, and they do not imply general async I/O support.
- `Send` rejection is targeted at moved smart-pointer wrapper captures during
  `thread::spawn`; there is no full auto-trait `Send`/`Sync` solver.
