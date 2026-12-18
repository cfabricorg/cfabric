# Rust Frontend (`src/frontend/rust/`)

CFabric includes a modular, zero-dependency C99 Rust frontend (`CF_FRONTEND_RUST`) built in Jenga tiers that lowers through CFabric's exact-width C99 pipeline — preserving full JIT, native executable, and `--verilog` FPGA HLS compatibility. `src/micro/micro_rust.c` delegates directly to the same `rs_` frontend blocks.

## Quick Start

```sh
./cfabric examples/micro/rust/sum_sq.rs
./cfabric --verilog -o vga_bars.v examples/fpga/mimas_v2/vga_bars.rs
./cfabric --lang=rust bench/rust/micro_grep.rs

make test-rust
python3 bench/bench_rust_vs_rustc.py
```

## Architecture

| File | Role |
| :--- | :--- |
| `src/frontend/rust/internal.h` | Shared token, span, AST, type, and module structs |
| `src/frontend/rust/lex.c` | Tokenizer with line/column spans, nested comments, numeric/byte-string literals |
| `src/frontend/rust/ast.c` | Arena allocator, struct/enum/const/trait/tuple/slice interning, `rs_ast_dump()` |
| `src/frontend/rust/parse.c` | Recursive-descent parser with precedence climbing and HLS attributes |
| `src/frontend/rust/mono.c` | Generic function monomorphization (`fn max_of<T>(...)` → `max_of__i32`) |
| `src/frontend/rust/check.c` | Scopes, shadowing, type inference, arity, trait impl completeness, field/index checks |
| `src/frontend/rust/borrow.c` | Branch-sensitive init analysis, delayed immutable init, move-after-use, `&mut self` checks |
| `src/frontend/rust/fold.c` | Shadow-aware `const` propagation and constant folding |
| `src/frontend/rust/emit_c.c` | Exact-width C99 emitter (shadowing-safe names, direct struct-literal stores, `static inline`) |
| `src/frontend/rust/rust.c` | `rust_compile_pipeline()` entry point behind `CF_FRONTEND_RUST` + `cf_q*` HLS helpers |

## Supported Subset

- **Types**: `i8`–`i64`, `u8`–`u64`, `isize`, `usize`, `f32`, `f64`, `bool`, `()`, `type` aliases, `char` literals (`'a'`, `'\n'`, `'\x41'`), fixed arrays `[T; N]`, slices `&[T]`, tuples `(T0, T1, ...)`, structs (with shorthand `Point { x, y }` and update `..p`), C-style enums, and single-payload tagged enums.
- **Control flow**: `if`/`else if`/`else` (statement & value), `if let`, `while`, `while let`, `for i in a..b` / `a..=b`, `for x in slice`, `loop` (including `let x = loop { break v; };`), labeled loops (`'outer:`), `break`/`continue`, `return`, `unsafe { }`, implicit tail expressions, tuple destructuring `let (a, mut b) = ...;`, and exhaustive `match` (literals, `|`, `..=`, `_`, payload destructuring).
- **Items & abstractions**: `fn`, `const fn`, generic `fn<T>` / `fn<T: Trait>` (with instantiation-time trait-bound checking), generic `struct<T>` / `enum<T>` (with turbofish `Opt::<i32>::Some(x)` and concrete `impl Opt<i32>`), built-in `Option<T>` / `Result<T, E>` prelude (with `.is_some()` / `.is_none()` / `.is_ok()` / `.is_err()` / `.unwrap()` / `.unwrap_or(d)`), integer methods (`.wrapping_add` / `.wrapping_sub` / `.wrapping_mul` / `.rotate_left` / `.rotate_right` / `.count_ones` / `.leading_zeros` / `.trailing_zeros` / `.min` / `.max`), `const`, `static`, `struct`, `enum`, `trait`, `impl` / `impl Trait for Type` (`self`, `&self`, `&mut self`), `pub`, inline `mod` / multi-file `mod foo;` / `use`, capturing & non-capturing closures (`let f = |a: i32| a + bias;`), `?` early-return propagation on tagged enums, `print!`, `println!`, `matches!`, `assert!`, `assert_eq!`, `assert_ne!`, byte literals `b'a'`, and byte-string literals `b"..."`.
- **Ownership / safety**: Lexical scoping & shadowing, `mut` tracking, delayed single-assignment immutable `let`, branch-sensitive uninitialized-read checks, move-after-use for non-Copy structs, `&mut self` mutability enforcement, `&mut self` receiver/argument aliasing checks, and deterministic move-aware LIFO `Drop` / RAII destructors.
- **HLS directives**: `#[hw]`, `#[pipeline]`, `#[unroll]`, `#[stream]`, and `cf_q8_8_mul` / `cf_q16_16_mul` / `cf_q15_sat_add`.

## Benchmark vs. `rustc 1.100.1`

All 10 unmodified zero-crate workloads in `bench/rust/` produce byte-for-byte identical stdout across `cfabric` JIT, `cfabric -o`, `rustc -C opt-level=0`, and `rustc -O` (`-C overflow-checks=no`) on Apple Silicon (warmed-up median of 5 runs):

| Workload | Output | `cfabric` compile | `rustc -O` compile | `cfabric` run | `rustc -O` run | Ratio (`cf/rsO`) | `cf` / `rsO` bin |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| `crc32.rs` | `2611773908` | 45.2 ms | 111.8 ms | 9.0 ms | 4.8 ms | 1.88× | 48 KB / 426 KB |
| `chacha20.rs` | `2260440712` | 45.6 ms | 113.9 ms | 50.1 ms | 28.2 ms | 1.78× | 48 KB / 426 KB |
| `bf.rs` | `22000` | 54.3 ms | 117.1 ms | 3.4 ms | 4.3 ms | 0.78× | 48 KB / 426 KB |
| `fnv1a.rs` | `2128` | 47.2 ms | 107.4 ms | 3.3 ms | 3.6 ms | 0.93× | 48 KB / 426 KB |
| `adler32.rs` | `14416` | 43.7 ms | 106.4 ms | 3.4 ms | 5.3 ms | 0.64× | 48 KB / 426 KB |
| `sha256.rs` | `451577199` | 50.3 ms | 125.3 ms | 61.9 ms | 23.8 ms | 2.60× | 48 KB / 426 KB |
| `micro_grep.rs` | `10000` | 50.1 ms | 119.6 ms | 4.0 ms | 3.8 ms | 1.06× | 48 KB / 426 KB |
| `lz77_mini.rs` | `9275000` | 51.1 ms | 113.1 ms | 4.8 ms | 3.8 ms | 1.26× | 32 KB / 426 KB |
| `base64.rs` | `3713215344` | 45.5 ms | 104.7 ms | 3.5 ms | 3.2 ms | 1.11× | 32 KB / 426 KB |
| `md5.rs` | `3147008614` | 43.8 ms | 121.4 ms | 6.7 ms | 6.0 ms | 1.12× | 32 KB / 426 KB |

## Limitations

No Cargo/crates, `std`, lifetimes/NLL, or `dyn Trait` (multi-arm `macro_rules!`, `panic!`, `todo!`, and `unimplemented!` are supported).
