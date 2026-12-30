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
the same 165 MiB file with an eight-worker limit. Times are median wall
milliseconds over nine warm runs. Lower is better. Every count is checked.
In the patterns, `␠` marks a trailing space.

Run `make bench-cfperl-readme` to [add or refresh a machine](doc/cfperl-benchmarks.md).

<!-- CFPERL-BENCH:BEGIN -->

### Apple M1 Max · Darwin arm64 · [apple-m1-max-darwin-arm64](bench/cfperl-results/apple-m1-max-darwin-arm64.json)

2026-12-30 · CFabric `b8990ed0c` · bgrep 0.1.9 · ripgrep 16.0.0 (rev 669cb4c755) · **High system load**

| Count pattern | CFgrep | bgrep | ripgrep |
| --- | ---: | ---: | ---: |
| `return` | **11.10** | 13.35 | 49.43 |
| `^static␠` | **9.30** | 16.98 | 42.96 |
| `^static (inline )?[a-z_]+` | **10.93** | 19.70 | 45.83 |
| `^(static\|extern)␠` | **12.81** | 16.95 | 64.16 |
| `(return\|break\|continue)[ ;]` | **14.81** | 18.75 | 88.58 |
| `(static\|extern) [a-z]+` | **11.22** | 14.24 | 66.38 |
| `(return\|continue)[ ;]` | **14.70** | 18.72 | 85.80 |
| `(TODO\|FIXME)[: ]` | **11.63** | 12.00 | 54.46 |
| `[a-z]+->[a-z]+` | **15.53** | 31.58 | 145.01 |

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
