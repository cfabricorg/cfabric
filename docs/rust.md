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

- **Types**: `i8`–`i64`, `u8`–`u64`, `isize`, `usize`, software C99 `i128` / `u128` (HLS-safe `{ uint64_t lo, hi; }`), `f32`, `f64`, `bool`, `()`, `type` aliases, `char` literals (`'a'`, `'\n'`, `'\x41'`), fixed arrays `[T; N]` (with `static const` promotion for immutable constant arrays), immutable & mutable slices `&[T]` / `&mut [T]` (with sub-slicing `&arr[lo..hi]`, `&mut arr[lo..hi]`, `.len()`, `.is_empty()`, `.swap(i, j)`, `.first()`, `.last()`, `.as_ptr()`, `.as_mut_ptr()`), raw pointers `*const T` / `*mut T` (deref read/write, `.add(n)`, `.offset(n)`, `size_of::<T>()`), tuples `(T0, T1, ...)`, structs (with shorthand `Point { x, y }` and update `..p`), C-style enums, and single-payload tagged enums.
- **Control flow**: `if`/`else if`/`else` (statement & value), `if let`, `while`, `while let`, `for i in a..b` / `a..=b`, `for x in slice`, `loop` (including `let x = loop { break v; };`), labeled loops (`'outer:`), `break`/`continue`, `return`, `unsafe { }`, implicit tail expressions, tuple destructuring `let (a, mut b) = ...;`, and exhaustive `match` (literals, `|`, `..=`, `_`, payload destructuring, tuple patterns `(a, b)`, and `if` match guards).
- **Items & abstractions**: `fn`, `const fn`, generic `fn<T>` / `fn<T: Trait>` (with instantiation-time trait-bound checking and `where T: Trait` clauses), generic `struct<T>` / `struct<T, const N: usize>` / `enum<T>` (with turbofish `Opt::<i32>::Some(x)` and concrete `impl Opt<i32>`), `Self` type inside `impl`, associated constants (`impl T { const C: i32 = ...; }`), built-in `Option<T>` / `Result<T, E>` prelude (with `.is_some()` / `.is_none()` / `.is_ok()` / `.is_err()` / `.unwrap()` / `.unwrap_or(d)`), endian conversions (`u32`/`u64::from_le_bytes`, `from_be_bytes`, `.to_le_bytes()`, `.to_be_bytes()`, with single-use `[u8; 4/8]` SROA forwarding), integer methods (`.wrapping_add` / `.wrapping_sub` / `.wrapping_mul` / `.wrapping_neg` / `.saturating_add` / `.saturating_sub` / `.rotate_left` / `.rotate_right` / `.swap_bytes` / `.abs` / `.clamp` / `.count_ones` / `.leading_zeros` / `.trailing_zeros` / `.min` / `.max`), `const`, `static`, `struct`, `enum`, `trait`, `impl` / `impl Trait for Type` (`self`, `&self`, `&mut self`), `pub`, inline `mod` / multi-file `mod foo;` / `use`, capturing & non-capturing closures (`let f = |a: i32| a + bias;`), `?` early-return propagation on tagged enums, `print!`, `println!`, `matches!`, `assert!`, `assert_eq!`, `assert_ne!`, byte literals `b'a'`, and byte-string literals `b"..."`.
- **Ownership / safety**: Lexical scoping & shadowing, `mut` tracking, delayed single-assignment immutable `let`, branch-sensitive uninitialized-read checks, move-after-use for non-Copy structs, `&mut self` mutability enforcement, `&mut self` receiver/argument aliasing checks, and deterministic move-aware LIFO `Drop` / RAII destructors.
- **HLS directives**: `#[hw]`, `#[pipeline]`, `#[unroll]`, `#[stream]`, and `cf_q8_8_mul` / `cf_q16_16_mul` / `cf_q15_sat_add`.

## Benchmark vs. `rustc 1.100.1`

All 14 unmodified zero-crate workloads in `bench/rust/` produce byte-for-byte identical stdout across `cfabric` JIT, `cfabric -o`, `rustc -C opt-level=0`, and `rustc -O` (`-C overflow-checks=no`) on Apple Silicon (warmed-up median of 3 runs):

| Workload | Output | `cfabric` compile | `rustc -O` compile | `cfabric` run | `rustc -O` run | Ratio (`cf/rsO`) | `cf` / `rsO` bin |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| `crc32.rs` | `2611773908` | 70.4 ms | 152.9 ms | 13.7 ms | 6.7 ms | 2.04× | 48 KB / 426 KB |
| `chacha20.rs` | `2260440712` | 66.8 ms | 168.9 ms | 79.9 ms | 44.5 ms | 1.79× | 48 KB / 426 KB |
| `bf.rs` | `22000` | 66.9 ms | 164.4 ms | 5.0 ms | 5.6 ms | 0.90× | 48 KB / 426 KB |
| `fnv1a.rs` | `2128` | 67.2 ms | 165.6 ms | 5.3 ms | 4.4 ms | 1.22× | 48 KB / 426 KB |
| `adler32.rs` | `14416` | 67.0 ms | 162.1 ms | 5.1 ms | 6.3 ms | 0.81× | 48 KB / 426 KB |
| `sha256.rs` | `451577199` | 67.3 ms | 181.9 ms | 39.5 ms | 37.9 ms | 1.04× | 48 KB / 426 KB |
| `micro_grep.rs` | `10000` | 67.6 ms | 158.0 ms | 4.5 ms | 5.3 ms | 0.86× | 48 KB / 426 KB |
| `lz77_mini.rs` | `9275000` | 65.8 ms | 165.4 ms | 6.5 ms | 5.5 ms | 1.19× | 32 KB / 426 KB |
| `base64.rs` | `3713215344` | 65.2 ms | 156.8 ms | 4.9 ms | 9.2 ms | 0.53× | 32 KB / 426 KB |
| `md5.rs` | `3147008614` | 97.1 ms | 175.4 ms | 9.6 ms | 31.2 ms | 0.31× | 48 KB / 426 KB |
| `quicksort.rs` | `1918917466` | 78.6 ms | 171.7 ms | 11.0 ms | 11.1 ms | 0.99× | 32 KB / 426 KB |
| `le_codec.rs` | `1712029248` | 69.0 ms | 170.8 ms | 11.3 ms | 4.6 ms | 2.46× | 32 KB / 426 KB |
| `siphash.rs` | `3408277992` | 68.0 ms | 177.3 ms | 18.3 ms | 7.4 ms | 2.48× | 32 KB / 426 KB |
| `poly1305.rs` | `178284247` | 71.1 ms | 189.9 ms | 6.4 ms | 9.0 ms | 0.72× | 32 KB / 426 KB |

## Limitations

No Cargo/crates, `std`, lifetimes/NLL, or `dyn Trait` (multi-arm `macro_rules!`, `panic!`, `todo!`, and `unimplemented!` are supported).
