# WebAssembly (`--wasm`) Target

CFabric compiles programs directly from its flat 16-byte netlist IR into compact,
self-contained WebAssembly (`.wasm`) modules via `src/arch/bitstream_wasm.c` —
no LLVM, Binaryen, or Emscripten required.

## Supported Frontends
- **C** (scalar integer/IEEE-754 FP, direct/indirect calls, linear memory)
- **Python** (pure scalar/loop/recursion/math modules — exports have the internal `__cf_py_` prefix stripped automatically)
- **TypeScript** (scalar functions & numeric loops)

## CLI Flags

| Flag | Description |
| :--- | :--- |
| `--wasm` / `--arch=wasm` | Emit a WebAssembly binary module (requires `-o <out.wasm>`) |
| `--target=wasm` / `--target=wasm32` | Aliases for `--wasm` |
| `--wasm-wasi` / `--target=wasm32-wasi` | Emit minimal WASI module: imports `wasi_snapshot_preview1.proc_exit` and exports `_start()` calling `main()` |
| `--wasm-js` | Emit ES-module glue `<out>.mjs` alongside `<out>.wasm` (works in Cloudflare Workers, browsers, Node, and Bun) |
| `--wasm-names` | Emit the optional `"name"` custom section for DevTools/stack traces |

## Clean Exports & Imports
- Defined functions are exported by name, along with linear `memory` and the indirect-call `table`.
- Python internal `__cf_py_` prefixes are stripped automatically (e.g., `def run():` exports as `exports.run`).
- External calls (`sin`, `cos`, `sqrt`, `printf`, etc.) become `"env"` function imports.

## Cloudflare Workers, Browsers, Node & Bun (`--wasm-js`)

```sh
cfabric --target=wasm --wasm-js -o collatz.wasm bench/python/collatz.py
```

The generated `collatz.mjs` exports `instantiate(wasmSource, extraEnv = {})`, which wires `Math.*`, `fmod`, and a lightweight `printf` C-string reader over linear `memory`:

```js
import wasm from "./collatz.wasm";
import { instantiate } from "./collatz.mjs";

export default {
  async fetch() {
    const { exports } = await instantiate(wasm);
    return new Response(String(exports.run())); // 323 (560-byte .wasm)
  },
};
```

## Minimal WASI (`--target=wasm32-wasi`)

```sh
cfabric --target=wasm32-wasi -o prog.wasm prog.c
```

When `main()` is defined, CFabric imports `wasi_snapshot_preview1.proc_exit(i32)` and exports `_start()`, which calls `main()`, wraps `i64` return values to `i32` when needed, and exits via `proc_exit(rc)`.

## Verified Benchmark Sizes (`bench/python/*.py`)

All 10 Python benchmarks compile to **under 1 KB** each, pass `wasm-validate`, and execute with exact CPython parity in Node/V8 (and Bun for `collatz`):

| Benchmark | `.wasm` size | `wasm-validate` | Node/V8 |
| :--- | ---: | :--- | ---: |
| `collatz` | **`560 B`** | `VALID` | `16.23 ms` |
| `fib_rec` | **`336 B`** | `VALID` | `11.02 ms` |
| `gcd_sum` | **`472 B`** | `VALID` | `26.82 ms` |
| `harmonic` | **`512 B`** | `VALID` | `21.08 ms` |
| `mandelbrot` | **`743 B`** | `VALID` | `4.45 ms` |
| `pi_leibniz` | **`640 B`** | `VALID` | `20.67 ms` |
| `sieve_count` | **`699 B`** | `VALID` | `1.58 ms` |
| `sin_sum` | **`609 B`** | `VALID` | `54.26 ms` |
| `sqrt_sum` | **`446 B`** | `VALID` | `21.45 ms` |
| `sum_sq` | **`393 B`** | `VALID` | `1.24 ms` |

## Verification

```sh
make CC=clang
python3 tests/test_wasm_multi.py
```

`tests/test_wasm_multi.py` verifies:
- All 10 Python benchmarks (`< 1 KB`, `wasm-validate`, clean `exports.run`, exact parity in Node & Bun)
- C → WASM (`fact(6) == 720`) via `.mjs` glue
- TypeScript → WASM (`sumTo(100) == 5050`) via `.mjs` glue
- `--target=wasm32-wasi` (`_start()` → `proc_exit(42)`)
