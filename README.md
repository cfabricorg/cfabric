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

2026-12-30 · CFabric `090c32032` · bgrep 0.1.9 · ripgrep 16.0.0 (rev 669cb4c755) · **High system load**

| Count pattern | CFgrep | bgrep | ripgrep |
| --- | ---: | ---: | ---: |
| `return` | **10.82 ms (2.73 ns)** | 13.74 ms (3.46 ns) | 49.91 ms (12.57 ns) |
| `^static␠` | **9.57 ms (2.41 ns)** | 17.06 ms (4.30 ns) | 43.17 ms (10.88 ns) |
| `^static (inline )?[a-z_]+` | **9.89 ms (2.49 ns)** | 17.06 ms (4.30 ns) | 45.25 ms (11.40 ns) |
| `^(static\|extern)␠` | **10.57 ms (2.66 ns)** | 13.72 ms (3.46 ns) | 62.18 ms (15.67 ns) |
| `(return\|break\|continue)[ ;]` | **14.15 ms (3.57 ns)** | 19.98 ms (5.03 ns) | 86.65 ms (21.83 ns) |
| `(static\|extern) [a-z]+` | **11.03 ms (2.78 ns)** | 14.57 ms (3.67 ns) | 65.83 ms (16.59 ns) |
| `(return\|continue)[ ;]` | **12.71 ms (3.20 ns)** | 17.99 ms (4.53 ns) | 78.72 ms (19.84 ns) |
| `(TODO\|FIXME)[: ]` | **9.76 ms (2.46 ns)** | 10.52 ms (2.65 ns) | 50.11 ms (12.63 ns) |
| `[a-z]+->[a-z]+` | **14.05 ms (3.54 ns)** | 30.25 ms (7.62 ns) | 138.81 ms (34.98 ns) |
| `^[A-Za-z_]` | **10.38 ms (2.61 ns)** | 23.03 ms (5.80 ns) | 142.20 ms (35.83 ns) |
| `[a-z]$` | **9.68 ms (2.44 ns)** | 114.94 ms (28.96 ns) | 406.19 ms (102.35 ns) |
| `[;{}]$` | **10.05 ms (2.53 ns)** | 42.38 ms (10.68 ns) | 255.94 ms (64.49 ns) |
| `^.$` | **9.90 ms (2.49 ns)** | 23.48 ms (5.92 ns) | 148.00 ms (37.29 ns) |
| `\);$` | **10.15 ms (2.56 ns)** | 25.12 ms (6.33 ns) | 102.61 ms (25.85 ns) |
| `(if\|in)` | **10.43 ms (2.63 ns)** | 30.99 ms (7.81 ns) | 215.90 ms (54.40 ns) |
| `(if\|in\|is\|it)` | **18.75 ms (4.72 ns)** | 39.45 ms (9.94 ns) | 257.52 ms (64.89 ns) |
| `(==\|!=\|<=\|>=)` | **15.31 ms (3.86 ns)** | 27.98 ms (7.05 ns) | 83.34 ms (21.00 ns) |
| `[0-9][0-9]` | **11.67 ms (2.94 ns)** | 21.04 ms (5.30 ns) | 388.19 ms (97.81 ns) |
| `[A-Z][a-z]+` | **12.11 ms (3.05 ns)** | 24.42 ms (6.15 ns) | 400.79 ms (100.99 ns) |
| `[a-z][a-z]$` | **10.31 ms (2.60 ns)** | 108.41 ms (27.32 ns) | 405.72 ms (102.23 ns) |
| `[a-z][a-z][0-9][0-9]` | **12.59 ms (3.17 ns)** | 72.60 ms (18.29 ns) | 395.63 ms (99.69 ns) |

<!-- CFPERL-BENCH:END -->

### Complex regexes across datasets

[Full results and reproduction steps](doc/cfgrep-complex.md) cover 22
patterns on C source, HTTP access logs, JSON events and CSV payments.
On the 96 MiB JSON file on macOS, `"level":"(INFO|WARN|ERROR|FATAL)"`
matched every record. bgrep took **27.07 ns per line** and cfgrep took
**36.84 ns per line**. The tables include previous cfgrep timings and
the Linux ARM64 Docker results.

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
