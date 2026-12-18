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

- **Types**: `i8`–`i64`, `u8`–`u64`, `isize`, `usize`, `f32`, `f64`, `bool`, `()`, fixed arrays `[T; N]`, slices `&[T]`, tuples `(T0, T1, ...)`, structs, C-style enums, and single-payload tagged enums.
- **Control flow**: `if`/`else if`/`else` (statement & value), `while`, `for i in a..b` / `a..=b`, `loop`, `break`, `continue`, `return`, implicit tail expressions, and `match` (literals, `|`, `..=`, `_`, payload destructuring).
- **Items & abstractions**: `fn`, generic `fn<T>`, generic `struct<T>` / `enum<T>` (with turbofish `Opt::<i32>::Some(x)`), `const`, `struct`, `enum`, `trait`, `impl` / `impl Trait for Type` (`self`, `&self`, `&mut self`), `pub`, inline `mod` / `use`, capturing & non-capturing closures (`let f = |a: i32| a + bias;`), `?` early-return propagation on tagged enums, `println!`, and byte-string literals `b"..."`.
- **Ownership / safety**: Lexical scoping & shadowing, `mut` tracking, delayed single-assignment immutable `let`, branch-sensitive uninitialized-read checks, move-after-use for non-Copy structs, `&mut self` mutability enforcement, and `&mut self` receiver/argument aliasing checks.
- **HLS directives**: `#[hw]`, `#[pipeline]`, `#[unroll]`, `#[stream]`, and `cf_q8_8_mul` / `cf_q16_16_mul` / `cf_q15_sat_add`.

## Benchmark vs. `rustc 1.100.1`

All 7 unmodified zero-crate workloads in `bench/rust/` produce byte-for-byte identical stdout across `cfabric` JIT, `cfabric -o`, `rustc -C opt-level=0`, and `rustc -O` (`-C overflow-checks=no`) on Apple Silicon (warmed-up median of 5 runs):

| Workload | Output | `cfabric` compile | `rustc -O` compile | `cfabric` run | `rustc -O` run | Ratio (`cf/rsO`) | `cf` / `rsO` bin |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| `crc32.rs` | `2611773908` | 45.6 ms | 108.4 ms | 9.9 ms | 7.2 ms | 1.37× | 48 KB / 426 KB |
| `chacha20.rs` | `2260440712` | 54.8 ms | 115.1 ms | 71.0 ms | 27.8 ms | 2.56× | 48 KB / 426 KB |
| `bf.rs` | `22000` | 43.9 ms | 128.5 ms | 3.0 ms | 6.0 ms | 0.50× | 48 KB / 426 KB |
| `fnv1a.rs` | `2128` | 43.5 ms | 110.4 ms | 3.7 ms | 4.7 ms | 0.78× | 48 KB / 426 KB |
| `adler32.rs` | `14416` | 47.6 ms | 109.8 ms | 4.9 ms | 6.6 ms | 0.73× | 48 KB / 426 KB |
| `sha256.rs` | `451577199` | 43.6 ms | 121.2 ms | 63.5 ms | 22.5 ms | 2.82× | 48 KB / 426 KB |
| `micro_grep.rs` | `10000` | 43.5 ms | 104.9 ms | 3.5 ms | 5.9 ms | 0.59× | 48 KB / 426 KB |

## Limitations

No Cargo/crates, `std`, lifetimes/NLL, `dyn Trait`, or `macro_rules!`.
