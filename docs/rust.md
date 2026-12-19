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

All 15 unmodified zero-crate workloads in `bench/rust/` produce byte-for-byte identical stdout across `cfabric` JIT, `cfabric -o`, `rustc -C opt-level=0`, and `rustc -O` (`-C overflow-checks=no`) on Apple Silicon (warmed-up median of 5 runs):

| Workload | Output | `cfabric` compile | `rustc -O` compile | `cfabric` run | `rustc -O` run | Ratio (`cf/rsO`) | `cf` / `rsO` bin |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| `crc32.rs` | `2611773908` | 45.1 ms | 243.5 ms | 11.6 ms | 4.5 ms | 2.54× | 48 KB / 426 KB |
| `chacha20.rs` | `2260440712` | 49.4 ms | 118.4 ms | 51.9 ms | 28.8 ms | 1.81× | 48 KB / 426 KB |
| `bf.rs` | `22000` | 47.3 ms | 125.0 ms | 3.7 ms | 3.6 ms | 1.02× | 48 KB / 426 KB |
| `fnv1a.rs` | `2128` | 51.7 ms | 115.9 ms | 3.0 ms | 3.4 ms | 0.88× | 48 KB / 426 KB |
| `adler32.rs` | `14416` | 46.8 ms | 114.2 ms | 3.5 ms | 3.6 ms | 0.97× | 48 KB / 426 KB |
| `sha256.rs` | `451577199` | 45.7 ms | 123.7 ms | 25.2 ms | 22.8 ms | 1.10× | 48 KB / 426 KB |
| `micro_grep.rs` | `10000` | 44.4 ms | 109.3 ms | 2.9 ms | 3.0 ms | 0.97× | 48 KB / 426 KB |
| `lz77_mini.rs` | `9275000` | 47.1 ms | 116.6 ms | 4.6 ms | 3.9 ms | 1.19× | 32 KB / 426 KB |
| `base64.rs` | `3713215344` | 46.5 ms | 107.0 ms | 3.4 ms | 3.2 ms | 1.07× | 32 KB / 426 KB |
| `md5.rs` | `3147008614` | 45.6 ms | 120.0 ms | 6.4 ms | 5.8 ms | 1.10× | 48 KB / 426 KB |
| `quicksort.rs` | `1918917466` | 44.9 ms | 112.4 ms | 6.5 ms | 6.7 ms | 0.97× | 32 KB / 426 KB |
| `le_codec.rs` | `1712029248` | 46.3 ms | 111.1 ms | 6.3 ms | 3.2 ms | 1.94× | 32 KB / 426 KB |
| `siphash.rs` | `3408277992` | 47.0 ms | 121.6 ms | 3.9 ms | 4.7 ms | 0.83× | 32 KB / 426 KB |
| `poly1305.rs` | `178284247` | 46.1 ms | 125.4 ms | 3.8 ms | 3.7 ms | 1.03× | 32 KB / 426 KB |
| `xoshiro256.rs` | `121605176` | 47.4 ms | 105.1 ms | 4.4 ms | 4.9 ms | 0.90× | 32 KB / 426 KB |

### Optimization Notes

- **`siphash.rs` (`0.83×`), `poly1305.rs` (`1.03×`), `xoshiro256.rs` (`0.90×`)** were closed in `c08da8f5` by iterating `pass_sroa` up to 4 times in `src/ir/opt.c` and bumping the `cf_batches_object_ir()` `OP_MEM_BLOCK` threshold from `> 4` to `> 64` bytes in `src/frontend/c/c_synth_expr.inc` and `src/frontend/c/c_synth_init.inc` (un-blocking SROA in `-o` binaries on ARM64).
- **Local dead-`OP_FFLOP_WR` elimination** in `pass_dce` (`src/ir/opt.c`) removes unconditionally overwritten Flip-Flop slot writes within a basic block (no intervening `OP_FFLOP_RD`, branch, label, or call). This also shrunk generated FPGA Verilog by 27% on `rs_sum_sq`/`py_sum_sq`/`d_sum_sq`/`mojo_sum_sq` (`3987B` → `2904B`).
- **`chacha20.rs` (`1.81×`)**: do *not* promote `s[16]` ahead of `Quarter q` (spills `q` from `x2..x5` to the stack and regresses badly).
- **`crc32.rs` (`2.54×`)**: inner loop is already a 9-instruction branchless `csel` loop; `rustc -O` wins by unrolling the 8-iteration bit loop.
- **`le_codec.rs` (`1.94×`)**: contiguous 4-byte/8-byte LE/BE loads are fused into unaligned `ldr` (+ `rev`); remaining gap is shared C/IR/ARM64 backend overhead.
- **SROA register-pool budget**: `pass_sroa` uses a per-pass cap (`sroa_int_bud`/`sroa_fp_bud` in `src/ir/opt_sroa.inc`). Subtracting *all* live `OP_FFLOP_RD`/`OP_FFLOP_WR` slots regresses `siphash24` (`promoted=0`) because it already has ≥6 live locals before SROA runs; any future cumulative cap should track only *SROA-added live* slots.

## Limitations

No Cargo/crates, `std`, lifetimes/NLL, or `dyn Trait` (multi-arm `macro_rules!`, `panic!`, `todo!`, and `unimplemented!` are supported).
