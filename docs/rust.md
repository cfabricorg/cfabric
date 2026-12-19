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
| `crc32.rs` | `2611773908` | 64.6 ms | 148.2 ms | 13.0 ms | 7.5 ms | 1.73× | 48 KB / 426 KB |
| `chacha20.rs` | `2260440712` | 65.3 ms | 163.2 ms | 79.3 ms | 44.0 ms | 1.80× | 48 KB / 426 KB |
| `bf.rs` | `22000` | 64.7 ms | 155.5 ms | 5.5 ms | 7.4 ms | 0.75× | 48 KB / 426 KB |
| `fnv1a.rs` | `2128` | 65.1 ms | 155.9 ms | 5.2 ms | 7.1 ms | 0.74× | 48 KB / 426 KB |
| `adler32.rs` | `14416` | 62.9 ms | 155.4 ms | 5.0 ms | 7.2 ms | 0.70× | 48 KB / 426 KB |
| `sha256.rs` | `451577199` | 65.4 ms | 177.2 ms | 38.9 ms | 34.6 ms | 1.12× | 48 KB / 426 KB |
| `micro_grep.rs` | `10000` | 64.4 ms | 152.1 ms | 5.8 ms | 6.8 ms | 0.85× | 48 KB / 426 KB |
| `lz77_mini.rs` | `9275000` | 64.9 ms | 158.3 ms | 7.9 ms | 7.1 ms | 1.10× | 32 KB / 426 KB |
| `base64.rs` | `3713215344` | 64.2 ms | 149.6 ms | 6.3 ms | 6.5 ms | 0.97× | 32 KB / 426 KB |
| `md5.rs` | `3147008614` | 64.8 ms | 169.7 ms | 9.7 ms | 9.6 ms | 1.01× | 48 KB / 426 KB |
| `quicksort.rs` | `1918917466` | 66.0 ms | 161.0 ms | 9.8 ms | 10.5 ms | 0.93× | 32 KB / 426 KB |
| `le_codec.rs` | `1712029248` | 66.3 ms | 158.7 ms | 10.1 ms | 6.2 ms | 1.64× | 32 KB / 426 KB |
| `siphash.rs` | `3408277992` | 65.7 ms | 179.5 ms | 6.0 ms | 8.3 ms | 0.73× | 32 KB / 426 KB |
| `poly1305.rs` | `178284247` | 66.4 ms | 176.9 ms | 5.7 ms | 6.7 ms | 0.84× | 32 KB / 426 KB |
| `xoshiro256.rs` | `121605176` | 65.6 ms | 151.0 ms | 8.0 ms | 7.1 ms | 1.13× | 32 KB / 426 KB |

### Optimization Notes (Remaining 3 Gaps > 1.13×)

- **`siphash.rs` (`0.73×`), `poly1305.rs` (`0.84×`), `xoshiro256.rs` (`1.13×`)** were closed in `c08da8f5` by iterating `pass_sroa` up to 4 times in `src/ir/opt.c` and bumping the `cf_batches_object_ir()` `OP_MEM_BLOCK` threshold from `> 4` to `> 64` bytes in `src/frontend/c/c_synth_expr.inc` and `src/frontend/c/c_synth_init.inc` (un-blocking SROA in `-o` binaries on ARM64).
- **`chacha20.rs` (`1.80×`, `79.3 ms` vs `44.0 ms`)**:
  - *Do not* promote `s[16]` ahead of `Quarter q`: changing `emit_zero_stack_bytes` to emit `MEM_U32` zero-inits lets `pass_sroa` promote all 16 words of `s[16]`, which spills `q` (`a, b, c, d`) out of caller-saved registers `x2..x5` to `[sp, #0xa0..#0xac]` and slows `chacha20.rs` from `79.3 ms` to `487.5 ms` (or `340.6 ms` with 4 words promoted).
  - *Real bottleneck*: each inlined `rotl32(d ^ a, imm)` emits `eor x15, x4, x3; mov w15, w15; ror w9, w15, #imm; mov x15, x9; mov w4, w15` (a dead `FFLOP_WR` of `v` back to its own `x15` slot sits between `ror w9` and the return `FFLOP_WR` to `x15`, followed by `OP_UXTW` into `w4`). Eliminating the dead self-write in IR or folding the `ror`/`mov`/`mov w` sequence in ARM64 codegen is the clean target.
- **`crc32.rs` (`1.73×`, `13.0 ms` vs `7.5 ms`)**: inner loop is already a 9-instruction branchless `csel` loop; `rustc -O` wins by unrolling the 8-iteration bit loop.
- **`le_codec.rs` (`1.64×`, `10.1 ms` vs `6.2 ms`)**: contiguous 4-byte/8-byte LE/BE loads are fused into unaligned `ldr` (+ `rev`); remaining gap is shared C/IR/ARM64 backend overhead.
- **SROA register-pool budget**: `pass_sroa` uses a per-pass cap (`sroa_int_bud`/`sroa_fp_bud` in `src/ir/opt_sroa.inc`). Subtracting *all* live `OP_FFLOP_RD`/`OP_FFLOP_WR` slots regresses `siphash24` (`6.0 ms` → `9.6 ms`, `promoted=0`) because it already has ≥6 live locals before SROA runs; any future cumulative cap should track only *SROA-added live* slots.

## Limitations

No Cargo/crates, `std`, lifetimes/NLL, or `dyn Trait` (multi-arm `macro_rules!`, `panic!`, `todo!`, and `unimplemented!` are supported).
