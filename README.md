# CFabric

[![CI](https://github.com/lasarux/cfabric/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/lasarux/cfabric/actions/workflows/ci.yml)

**A zero-dependency C99 compiler, embeddable micro-JIT, WebAssembly emitter and
Verilog-2001 FPGA HLS toolchain.**

CFabric compiles C99 (plus Ada, Chapel, Fab, HolyC, Rust, Vala, V, Python,
TypeScript, Swift, C++, Objective-C, CFPerl and other frontends) through a
**zero-`malloc` flat 16-byte circuit netlist IR** into native machine code
(ARM64, x86-64, RISC-V 64, x86-32, Windows PE32+/COFF), WebAssembly,
bare-metal images, ELF64 objects, or synthesizable Verilog-2001 RTL.

![CFabric running the Game Boy emulator, the 1987 Juggler raytracer, and the TIGR rasteriser](docs/images/hero.png)

*Compiled and JIT-executed by CFabric: Libbet on the Game Boy core, Eric
Graham's 1987 Juggler, and the TIGR rasteriser.*

## What it does

- **Compile C99 fast.** ~5.46 ms wall-clock compile across 20 benchmarks (6.4×
  faster than `clang -O3`, 1.7× faster than TinyCC) at ~99.5% of `clang -O3`
  runtime on Apple Silicon.
- **Compile real programs, not toys.** `doomgeneric` (82 TUs), a Game Boy
  emulator, and the unmodified 9.8 MB SQLite 3.55 amalgamation + `shell.c`
  ([`docs/sqlite.md`](docs/sqlite.md)).
- **Embed it.** Ship the C99 JIT as `libcfabric`, or as a position-independent
  image library via [`meson.build`](meson.build)
  ([`include/cf_image.h`](include/cf_image.h)).
- **Target hardware.** Native, wasm32, JVM, LLVM IR, eBPF, s390x, FPGA HLS, and
  a long list of embedded and retro targets — see
  [`doc/targets.md`](doc/targets.md).
- **Synthesize the runtime.** `cfrt_*` capabilities (CRC-32, a Lisp, a bytecode
  evaluator that synthesizes, …) are emitted on demand as netlist nodes, so a
  program that calls one needs no header, runtime library or link step
  ([`docs/rt-runtime.md`](docs/rt-runtime.md), `--rt-list`).
- **Run quantum circuits.** An OpenQASM 2/3 subset (`.qasm` / `--lang=qasm`)
  lowers to three embedded CORE runtimes: statevector (≤24 qubits), density
  matrix (≤10, exact noise) and Clifford stabilizer (≤1024 qubits) — see
  [`docs/qasm.md`](docs/qasm.md).

## Learn more about the languages it speaks

- **Chapel** — typed numerical subset, strided views, `forall`, reductions and
  CUDA/MLX projections: [`docs/chapel.md`](docs/chapel.md) ·
  [`examples/chapel/`](examples/chapel/) ·
  [chapel-lang.org](https://chapel-lang.org/)
- **C** — the primary frontend, the micro-JIT ABI, and the `--verilog` HLS
  source language: [`docs/architecture.md`](docs/architecture.md) ·
  [`docs/fpga-hls.md`](docs/fpga-hls.md) ·
  [C99 (ISO/IEC 9899:1999)](https://www.iso.org/standard/29237.html)
- **Every other frontend** (Ada, C++, Objective-C, Swift, CFPerl, Fab, HolyC,
  Rust, Vala, V, Python, TypeScript, Ruby, Lua, Lisp, DYNAMO, Wren, Typed
  Forth, assembly and the micro-languages):
  [`doc/languages.md`](doc/languages.md)

## Quick start

Requires a C99 compiler and `make`. Differential and FPGA suites optionally use
`clang`, Python 3, `verilator`, `yosys`, and `nextpnr-ice40`.

```sh
make                          # builds cfabric + libcfabric.so/.dylib
./cfabric examples/c/raytracer.c
./cfabric --verilog --tb -o gcd16.v examples/fpga/mimas_v2/gcd_mimas.zig
./cfabric --version

make CC=clang check           # -Wall -Wextra -Werror build
make test-portable            # portable C99 + differential suite
```

| Host | Builds | `make test` | `make test-portable` |
| :--- | :---: | :---: | :---: |
| macOS 14+ (Apple Silicon) | ✅ | ✅ full matrix | ✅ |
| macOS x86-64 (Rosetta slice) | ✅ | ✅ | ✅ |
| Linux x86-64 / ARM64 | ✅ | — (macOS suites) | ✅ (`gcc` + `clang`) |

## Four ways to use it

1. **Standalone C99 JIT & native compiler** — `./cfabric examples/c/sudoku.c`.
2. **Embeddable micro-JIT** — `#include "cfabric.h"` in `libcfabric`.
3. **FPGA HLS** — `./cfabric --verilog -o accel.v kernel.c`.
4. **Bare-metal kernels** — `./cfabric --bare-metal --arch=arm64 -o cos.bin`.

Details, flags, stdin handling and DWARF debugging:
[`doc/using.md`](doc/using.md).

## Tools

- **`cfpkg`** — Cargo-style package manager and build tool:
  [`docs/cfpkg.md`](docs/cfpkg.md) · [quickstart](doc/cfpkg-quickstart.md)
- **`cfdoc`** — offline API and source browser (`make docs`):
  [`docs/cfdoc.md`](docs/cfdoc.md)
- **`cfabric lsp`** — stdio language server: [`docs/lsp.md`](docs/lsp.md)

## CFPerl grep benchmarks

[CFgrep](examples/cfperl/grep.pl), bgrep and ripgrep count matching lines in
the same 165 MiB file with an eight-worker limit. Each cell shows median
wall time over nine warm runs, followed by nanoseconds per input line
in parentheses. The per-line figure divides the full command time by
3,968,690 lines. Lower is better. Every count is checked.
In the patterns, `␠` marks a trailing space.

Run `make bench-cfperl-readme` to [add or refresh a machine](doc/cfperl-benchmarks.md).

<!-- CFPERL-BENCH:BEGIN -->

### Apple M1 Max · Darwin arm64 · [apple-m1-max-darwin-arm64](bench/cfperl-results/apple-m1-max-darwin-arm64.json)

2026-12-30 · CFabric `e142b73d8` · bgrep 0.1.9 · ripgrep 16.0.0 (rev 669cb4c755) · **High system load**

| Count pattern | CFgrep | bgrep | ripgrep |
| --- | ---: | ---: | ---: |
| `return` | **8.75 ms (2.21 ns)** | 11.02 ms (2.78 ns) | 39.10 ms (9.85 ns) |
| `^static␠` | **7.71 ms (1.94 ns)** | 13.36 ms (3.37 ns) | 34.43 ms (8.68 ns) |
| `^static (inline )?[a-z_]+` | **9.34 ms (2.35 ns)** | 17.34 ms (4.37 ns) | 36.57 ms (9.22 ns) |
| `^(static\|extern)␠` | **9.78 ms (2.46 ns)** | 12.31 ms (3.10 ns) | 51.60 ms (13.00 ns) |
| `(return\|break\|continue)[ ;]` | **12.99 ms (3.27 ns)** | 17.22 ms (4.34 ns) | 71.45 ms (18.00 ns) |
| `(static\|extern) [a-z]+` | **9.43 ms (2.37 ns)** | 11.45 ms (2.89 ns) | 53.45 ms (13.47 ns) |
| `(return\|continue)[ ;]` | **10.21 ms (2.57 ns)** | 13.54 ms (3.41 ns) | 62.72 ms (15.80 ns) |
| `(TODO\|FIXME)[: ]` | **7.92 ms (2.00 ns)** | 8.50 ms (2.14 ns) | 40.27 ms (10.15 ns) |
| `[a-z]+->[a-z]+` | **11.47 ms (2.89 ns)** | 23.02 ms (5.80 ns) | 109.99 ms (27.71 ns) |
| `^[A-Za-z_]` | **8.50 ms (2.14 ns)** | 17.70 ms (4.46 ns) | 112.83 ms (28.43 ns) |
| `[a-z]$` | **8.22 ms (2.07 ns)** | 86.44 ms (21.78 ns) | 320.01 ms (80.63 ns) |
| `[;{}]$` | **8.30 ms (2.09 ns)** | 31.81 ms (8.02 ns) | 201.73 ms (50.83 ns) |
| `^.$` | **8.23 ms (2.07 ns)** | 18.80 ms (4.74 ns) | 117.85 ms (29.70 ns) |
| `\);$` | **8.00 ms (2.01 ns)** | 19.22 ms (4.84 ns) | 81.63 ms (20.57 ns) |

<!-- CFPERL-BENCH:END -->

## Documentation map

| Area | Read |
| :--- | :--- |
| Architecture & IR | [`docs/architecture.md`](docs/architecture.md) |
| Performance | [`docs/performance.md`](docs/performance.md) |
| Targets (every backend) | [`doc/targets.md`](doc/targets.md) |
| Frontends & languages | [`doc/languages.md`](doc/languages.md) |
| Using the compiler | [`doc/using.md`](doc/using.md) |
| Testing & verification | [`doc/testing.md`](doc/testing.md) |
| Runtime & synthesized capabilities | [`docs/rt-runtime.md`](docs/rt-runtime.md) |

## License

[MIT](LICENSE)
