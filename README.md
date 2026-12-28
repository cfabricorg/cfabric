# CFabric

[![CI](https://github.com/lasarux/cfabric/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/lasarux/cfabric/actions/workflows/ci.yml)

**A zero-dependency C99 compiler, embeddable micro-JIT, WebAssembly emitter, and Verilog-2001 FPGA HLS toolchain.**

CFabric compiles C99 (plus Ada, Fab, HolyC, Rust, Vala, V, and FPGA-focused micro-languages) through a **zero-`malloc` flat 16-byte circuit netlist IR** into native machine code (ARM64, x86-64, RISC-V 64, x86-32, Windows PE32+/COFF), WebAssembly (`wasm32`), bare-metal images (including ARM32, RISC-V 32, PowerPC 32, MIPS32, PlayStation 1, Nintendo 64, Sega Genesis, Sega Saturn and OpenRISC), s390x ELF64 objects and images for Linux and experimental z/OS simulation, or synthesizable Verilog-2001 RTL.

![CFabric running the Game Boy emulator, the 1987 Juggler raytracer, and the TIGR rasteriser](docs/images/hero.png)

*Compiled and JIT-executed by CFabric: Libbet on the Game Boy core, Eric Graham's 1987 Juggler, and the TIGR rasteriser.*

### Why CFabric?
- **Tiny & fast**: ~5.46 ms wall-clock compile across 20 benchmarks (6.4× faster than `clang -O3`, 1.7× faster than TinyCC) while achieving **99.5% of `clang -O3` runtime** on Apple Silicon.
- **Real-world C99**: Compiles `doomgeneric` (82 TUs), a Game Boy emulator, and the unmodified 9.8 MB **SQLite 3.55 amalgamation + `shell.c`** ([`docs/sqlite.md`](docs/sqlite.md)).
- **Embeddable**: Ship the C99 JIT as `libcfabric` or a position-independent image library via [`meson.build`](meson.build) ([`include/cf_image.h`](include/cf_image.h)).
- **FPGA HLS (`--verilog`)**: Emits exact-width `[W-1:0]` 2-process FSMD Verilog-2001 with multi-cycle `ST_DIV` division, verified in Verilator, Lattice iCE40UP5K (`nextpnr-ice40`), and Spartan-6 (`XC6SLX9` Numato Mimas V2 VGA).
- **Synthesized runtime**: `cfrt_*` capabilities (CRC-32, saturating DSP add, a caller-owned ring buffer and arena, a multi-producer channel, a Lisp, and a bytecode evaluator that synthesizes) are emitted on demand — as netlist nodes, as a C body appended to the program and compiled into the netlist, or as compiled C bound into the native image — so a program that calls one needs no header, no runtime library and no link step ([`docs/rt-runtime.md`](docs/rt-runtime.md), `--rt-list`).

---

## Quick Start

Requires a C99 compiler and `make`. Differential and FPGA suites optionally use `clang`, Python 3, `verilator`, `yosys`, and `nextpnr-ice40`.

```sh
make                          # builds cfabric + libcfabric.so/.dylib
./cfabric examples/c/raytracer.c
./cfabric --verilog --tb -o gcd16.v examples/fpga/mimas_v2/gcd_mimas.zig
./cfabric --version

make CC=clang check           # -Wall -Wextra -Werror build
make test-portable            # portable C99 + differential suite
make test-par                 # full macOS matrix run concurrently
make test-selfhost            # the compiler compiles its own sources
```

| Host | Builds | `make test` | `make test-portable` |
| :--- | :---: | :---: | :---: |
| macOS 14+ (Apple Silicon) | ✅ | ✅ full matrix | ✅ |
| macOS x86-64 (Rosetta slice) | ✅ | ✅ | ✅ |
| Linux x86-64 / ARM64 | ✅ | — (macOS suites) | ✅ (`gcc` + `clang`) |

---

## Language server

Run `cfabric lsp` for the experimental stdio language server. See
[editor setup and supported features](docs/lsp.md).

---

## Source documentation (`cfdoc`)

Run `make docs` to browse CFabric itself at `build/cfdoc/index.html`.
Keep the compressed `part-*.js` files alongside the index.

Generate a searchable offline API and source browser for the polyglot example.

```sh
make cfdoc
./cfdoc --deps -o build/cfdoc-demo examples/cfpkg_polyglot_demo/app
./cfdoc query methods Spec examples/cfpkg_polyglot_demo/app
```

Open `build/cfdoc-demo/index.html`. See [CFDoc](docs/cfdoc.md) for CSS,
Markdown, GNU Info, JSON and the terminal browser, or the
[agent guide](docs/lsp.md#ai-agents-and-mcp-adapters) for live buffers.

## Package tool (`cfpkg`)

Build CFabric itself with the standalone C99 package tool and a host compiler.

```sh
cc -std=c99 -O2 tools/cfpkg/*.c src/lsp/json.c -o cfpkg
./cfpkg build -j
./cfpkg run -- --version
```

The [native C guide](docs/cfpkg-native.md) covers generated files, tasks,
cross-compilation and installation. The rebuilt tools are in
`target/host/dev/bin`. Use that directory for CFabric package commands.

```sh
export PATH="$PWD/target/host/dev/bin:$PATH"
./cfpkg new demo && cd demo
../cfpkg new --lang python py_demo
../cfpkg run
../cfpkg test
../cfpkg tree
../cfpkg import cargo --workspace ../some-cargo-workspace
../cfpkg import pyproject --dry-run pyproject.toml
../cfpkg import requirements
../cfpkg import v --print ../some-v-project/v.mod
../cfpkg import cpan --print ../some-perl-project/META.json
```

It supports Cargo-style manifests, path/registry/local-git dependencies
(including online checksum-verified `.crate` downloads and offline cache
extraction, renames, optional dependencies, and features), multi-target
packages, profiles and custom targets,
workspaces with `default-members`, deterministic lockfiles and fingerprint
caching, build scripts with rerun directives, Cargo manifest import, JSON
metadata, source packing, binary installation, and automatic rebuilding with
`cfpkg build --watch`.

See [`docs/cfpkg.md`](docs/cfpkg.md) for the full guide, manifest reference,
known limitations, and the TODO/future-work list (including path-dependency
packaging/vendoring and registry automation). Checked-in examples live in
[`examples/cfpkg-demo`](examples/cfpkg-demo),
[`examples/cfpkg-python-demo`](examples/cfpkg-python-demo), and
[`examples/cargo-import-demo`](examples/cargo-import-demo).

---

## Targets at a Glance

| Tier | Targets | Status & Notes | Docs |
| :--- | :--- | :--- | :--- |
| **Native & Hosted** | ARM64, x86-64, RV64, x86-32, wasm32, Windows x64 (`PE32+`/`COFF`) | Full C99 + `libc` FFI, in-process JIT (host ISA), `-c` objects, `--link --jobs N`, `--parallel` | [`architecture.md`](docs/architecture.md), [`windows-target.md`](docs/windows-target.md) |
| **BPF** | `--target=bpfel-linux`, `--target=sbpf-solana` | Experimental native eBPF objects and Solana sBPF v0 programs from freestanding C. | [`bpf-target.md`](docs/bpf-target.md) |
| **LLVM IR** | `--arch=llvm` or `--llvm` | Emit a readable `.ll` module from C or HolyC. Use Clang to optimize and link it. | [`llvm-target.md`](docs/llvm-target.md) |
| **JVM** | `--jvm` → one `CFProgram.class` (classfile v52) | Scalar integer/FP C, branches, recursion, calls, typed memory, address-taken locals, a libc shim (`printf`/`snprintf`, `malloc`, `memcpy`, strings, `strto*`, math), function pointers, atomics, variadic definitions, computed goto, `alloca`, `qsort`, a runtime-`printf`/`vsnprintf` formatter, `strto*` saturation and `inf`/`nan`/hex spellings, a `malloc` free list with coalescing, per-object SROA scoping, through a verified typed stack IR. Provably-safe globals are Java primitive arrays; the rest uses a shadow `byte[]` heap. A verifier-derived `StackMapTable` feeds the v52 verifier, >64 KiB methods (frames included) split into state-passing single-entry regions of blocks, and self tail calls loop. No native SIMD lowering (vectorised C runs as scalar). 50/50 programs in the differential corpus match `clang -O2` byte-for-byte on stdout | [`jvm-target.md`](docs/jvm-target.md) |
| **FPGA HLS** | Verilog-2001 (`--verilog`), Lattice iCE40UP5K, Spartan-6 (Mimas V2) | Exact-width `[W-1:0]` FSMD, multi-cycle `ST_DIV`, `#pragma cf hls`, `#[hw]`/`@hw`/`@hls` | [`fpga-hls.md`](docs/fpga-hls.md), [`M6_FPGA_SYNTHESIS.md`](docs/M6_FPGA_SYNTHESIS.md), [`mimas_v2`](examples/fpga/mimas_v2/README.md) |
| **LoongArch** | LA64 (LP64D) | Experimental QEMU virt images, standalone Linux executables and relocatable ELF64 objects. | [LoongArch64](docs/loongarch64-target.md) |
| **Enterprise** | s390x (IBM z/Architecture, big-endian LP64) | Experimental scalar FP and integer atomics. Built-in big-endian ELF64 linker, static Linux syscall startup, standalone z/OS images with IBM-1047 literals and simulated side-deck imports. Native GOFF/XPLINK, SIMD and TLS remain unsupported. | [`s390x-target.md`](docs/s390x-target.md) |
| **Embedded & Retro** | AVR5 (ATmega328P, Intel HEX or raw flash), ARM32 (ARMv7-A), RISC-V 32 (RV32IMAFD), PowerPC 32 (PPC440), MIPS32 (big-endian O32), PlayStation 1 (MIPS R3000A, PS-X EXE), Nintendo 64 (MIPS R4300i, cartridge ROM), Sega Genesis (M68000, cartridge ROM), Sega Saturn (SH-2, CD image / boot ROM cartridge), OpenRISC 1000, Xtensa (ESP32/S2/S3), Z80 (CP/M, ZX, MSX1, MSX2, Amstrad CPC), Game Boy SM83, 6502 (C64, Apple II/I, BBC Micro, Atari 800, NES), 65816 (SNES), 68000 (Atari ST, Amiga), 8086 (`.COM`/`.EXE`), i386/DOS protected-mode `.EXE`, PDP-11 | Experimental integer C subsets validated against vendor assemblers (`xtensa-esp-elf-as`, `sjasmplus`, `ca65`, `m68k-elf-as`) and emulators; the 32-bit ARM, RISC-V, PowerPC, MIPS and OpenRISC images are booted under QEMU, the PS1 image runs in PCSX-Redux, the N64 image in ares, the Genesis image in jgenesis and MAME, and the Saturn SH-2 code under QEMU sh4 (full Saturn BIOS boot is experimental and not yet verified) | [`avr-target.md`](docs/avr-target.md), [`arm32-target.md`](docs/arm32-target.md), [`rv32-target.md`](docs/rv32-target.md), [`ppc32-target.md`](docs/ppc32-target.md), [`mips32-target.md`](docs/mips32-target.md), [`ps1-target.md`](docs/ps1-target.md), [`n64-target.md`](docs/n64-target.md), [`genesis-target.md`](docs/genesis-target.md), [`saturn-target.md`](docs/saturn-target.md), [`or1k-target.md`](docs/or1k-target.md), [`xtensa-plan.md`](docs/xtensa-plan.md), [`z80-8bit-graphics.md`](docs/z80-8bit-graphics.md), [`6502-targets.md`](docs/6502-targets.md), [`65816-target.md`](docs/65816-target.md), [`68k-targets.md`](docs/68k-targets.md), [`dos-8086-target.md`](docs/dos-8086-target.md), [`dos32-target.md`](docs/dos32-target.md), [`pdp11-target.md`](docs/pdp11-target.md) |

On Linux x86-64, AArch64, RV64 and s390x, the experimental
[`--syscalls` flag](docs/linker.md#experimental-inline-syscalls) can make static
binaries smaller by replacing selected libc calls with inline kernel calls.
On macOS arm64 and x86-64, the same flag inlines selected BSD syscalls.
Inlined calls do not set `errno`.

### Retro Mandelbrot Gallery

| Z80 (CP/M, ZX Spectrum, MSX1) | Game Boy SM83 (`gb_cli`) | 6502 (C64, Apple II, Apple I) |
| :---: | :---: | :---: |
| ![Z80 Mandelbrot](docs/img/mandel_z80.png) | ![Game Boy Mandelbrot](docs/img/mandel_gb.png) | ![6502 Mandelbrot](docs/img/mandel_6502.png) |

| Motorola 68000 (Atari ST, Amiga) | Digital PDP-11 (in-tree interpreter) | Amstrad CPC 464/664 (Mode 1, `.dsk`/`.sna`) |
| :---: | :---: | :---: |
| ![68000 Mandelbrot](docs/img/mandel_68k.png) | ![PDP-11 Mandelbrot](docs/img/mandel_pdp11.png) | ![Amstrad CPC Mandelbrot](docs/img/mandel_cpc.png) |

| MSX2 (V9938, SCREEN 5) | BBC Micro (Mode 5, Acorn DFS) | MS-DOS VGA (320×200×256) |
| :---: | :---: | :---: |
| ![MSX2 Mandelbrot](docs/img/mandel_msx2.png) | ![BBC Micro Mandelbrot](docs/img/mandel_bbc.png) | ![MS-DOS VGA Mandelbrot](docs/img/mandel_dos32.png) |

| Atari 800 (ANTIC Mode 8) | NES (CHR-RAM, four shades) | SNES (BG1 4bpp, LoROM) |
| :---: | :---: | :---: |
| ![Atari 800 Mandelbrot](docs/img/mandel_atari800.png) | ![NES Mandelbrot](docs/img/mandel_nes.png) | ![SNES Mandelbrot](docs/img/mandel_snes.png) |

| Vectrex (Motorola 6809, vector display) | PlayStation 1 (MIPS R3000A, GPU) | Nintendo 64 (MIPS R4300i, VI) | Sega Genesis (Motorola 68000, VDP) |
| :---: | :---: | :---: | :---: |
| ![Vectrex Mandelbrot](docs/img/mandel_vectrex.png) | ![PlayStation 1 Mandelbrot](docs/img/mandel_ps1.png) | ![Nintendo 64 Mandelbrot](docs/img/mandel_n64.png) | ![Sega Genesis Mandelbrot](docs/img/mandel_genesis.png) |

---

## Supported Languages

| Frontend | Status | Extensions / `--lang` | Scope & Role |
| :--- | :--- | :--- | :--- |
| **C99 + `libc` FFI** | **Mature (Primary)** | `.c`, `.h` / `--lang=c` | Full C99 compiler, micro-JIT, and primary `--verilog` HLS frontend. |
| **Ada** | **Experimental** | `.adb`, `.ads`, `.ada` / `--lang=ada` | Protected objects, guarded entries, tasks and scalar programs. [Guide](docs/ada.md) · [Mailbox](examples/ada/mailbox.adb) |
| **Objective-C** | **Experimental** | `.m`, `.objc` / `--lang=objc` | macOS Clang integration, native JIT subset and mixed Swift/C linking. [Guide](docs/objc.md) · [Examples](examples/objc/) |
| **HolyC** | **Experimental** | `.HC`, `.hc`, `.holyc` / `--lang=holyc` | TempleOS-style core (`-std=holyc`) and [holyc-lang](https://github.com/Jamesbarford/holyc-lang) extensions (`-std=holyc-lang`, default), with direct IR generation, host-JIT `#exe` and native assembly. [Guide](docs/holyc.md) · [Examples](examples/holyc/) |
| **Chapel** | **Experimental** | `.chpl` / `--lang=chapel` | Typed numerical subset, strided input views, `forall`, reductions and CUDA/MLX projections. [Guide](docs/chapel.md) · [Examples](examples/chapel/) |
| **Fab** | **Stable** | `.fab` / `--lang=fab` | Indentation-based systems & HLS language lowering through the C frontend. |
| **Vala** | **Experimental** | `.vala` / `--lang=vala` | Direct netlist frontend (typed inference, structs/classes, native ABI, `--verilog`). [Guide](docs/vala.md) |
| **V** | **Experimental** | `.v` / `--lang=v` | Direct netlist frontend (modules, cross-file C headers, joinable threads/`spawn`, collections/maps/moves/checked indexing, embedded-zero strings, sum-type reflection, generics, x86-64 `asm` blocks — compiles the Vinix kernel to an object, Darwin 64-bit inode ABI, JIT/objects, `--verilog`). [Roadmap](src/frontend/v/ROADMAP.md) |
| **Rust** | **Experimental** | `.rs` / `--lang=rust` / `--lang=microrust` | Direct IR lowering from the typed, borrow-checked AST. Tiers 1–22 (`fn<T>`, `struct<T, const N>`, tagged `enum`, `match` guards/tuple patterns, `trait`/`Self`/`where`/assoc consts, `&[T]`/`&mut [T]` sub-slices, raw ptrs, `i128`/`u128`, endian/wrapping/saturating methods, move-aware `Drop`, multi-arm `macro_rules!`, `const fn`, `static`, `unsafe`, `#[hw]`/`--verilog`, self-contained `-o` exes). [Guide](docs/rust.md) · [Benchmarks](bench/rust/) |
| **CFPerl** | **Experimental** | `.pl`, `.pm` / `--lang=cfperl` | Perl 5 subset with regexes, modules, threads and native executables. [Guide](docs/cfperl.md) · [grep.pl](examples/cfperl/grep.pl) |
| **Python** | **Experimental** | `.py` / `--lang=python` | Direct netlist IR frontend (zero C transpilation) with reusable CORE runtime groups (`exc`, `vec`, `intern`, `obj`, `strops`, `rng`, `hash`, `re`, `json`, `async`, default-on optional `http` via `CF_RT_HTTP=1`): closures/`nonlocal`/`lambda`, classes/multi-base C3 MRO/`super()`/`__init_subclass__`/reflection, `async`/`await` + `yield` generators on `cfrt_fiber_*`, lists/dicts/sets/comprehensions, strings/f-strings, `f64` floats, `try`/`except`/`finally`/`raise`, `with`, keyword args, built-in `math`/`sys`/`time`/`random`/`os`/`string`/`hashlib`/`binascii`/`re`/`json`/`cf_http`/`open()`, native `-o` HTTP/1.1 servers (**`35 KB`**, **`8,321 RPS`** / **`26.4×`** vs FastAPI), opt-in `dlopen()` `libpython` hybrid auto-JIT (`--py-hybrid`, zero-`ctypes` `METH_FASTCALL` trampoline, `fallback=0`, `53.7 ns` `lerp` / `32.9×` `harmonic`), and `cfpkg --lang python` + `import pyproject` + `import requirements` (PyPI SHA-256), and `--build-py-ext` AOT CPython extensions from Python, C, Vala, TypeScript, Typed Forth, Rust, V, Fab and HolyC scalar functions. [Guide](docs/python.md) |
| **Tier-1 FPGA Micro-Languages** | **Experimental** | **MicroZig** (`.zig`), **MicroMATLAB** (`.m`), **MicroPython** (`--lang=micropython` / `.py` + `--verilog`) | FPGA-focused subsets (`src/micro/`) with explicit `i8`–`u64` widths, `@hw`/`@hls` directives, and opt-in fixed-point helpers (`cf_q8_8_mul`, `cf_q16_16_mul`, `cf_q15_sat_add`). [HLS Guide](docs/fpga-hls.md) |
| **MicroWren** | **Experimental** | `.wren` / `--lang=wren` | Closed-world Wren-syntax subset: classes, getters, methods and scalar fields, statically resolved for native and synthesizable integer HLS. [Guide](docs/micro-wren.md) |
| **Hosted Wren** | **Baseline** | `--lang=wrenvm` | Full Wren on the embedded upstream VM (GC, fibers, closures, modules); semantic oracle and future fallback for native compilation. Direct host run only. [Guide](docs/wren-hosted.md) |
| **Native Wren** | **Experimental** | `--lang=wren-native` | Closed-world dynamic Wren classes/methods with boxed values, shared CORE GC/fibers/maps/strings/IC, shadow-rooted frames, numeric fast paths with bytecode deopt, optional embedded `meta` runtime VM, and in-process hosted linking; tested differentially against hosted Wren and upstream suites. [Guide](docs/wren-native.md) |
| **TypeScript & Typed Forth** | **Experimental** | `.ts` / `--lang=ts`, `.tforth` / `--lang=tforth` | Native TS with packed dense arrays, speculative `int64` loop versioning, unboxed masked `bigint`, `JSON.parse`/`JSON.stringify`, 128-bit ARM64 NEON / x86-64 SSE2 vectorization, and `--parallel[=N]` multi-threading ([Codegen & Bun benchmark](docs/typescript-codegen.md), [TS examples](examples/ts/)); stack-effect checked Forth ([Guide](docs/tforth/README.md)). |
| **Ruby** | **Experimental** | `.rb` / `--lang=ruby` | Direct IR, JIT, objects and native executables for a statically specialized subset with methods, classes, interpolation, arrays, hashes and inline blocks. [Guide](docs/ruby.md) · [squares.rb](examples/ruby/squares.rb) |
| **Lua** | **Experimental** | `.lua` / `--lang=lua` | Direct CFabric IR, JIT, objects and native executables for a statically specialized subset. [Guide](src/frontend/lua/README.md) |
| **Lisp** | **Experimental** | `.lisp` / `--lang=lisp` | [Direct IR](docs/rt-runtime.md#the-lisp-frontend) with native recursion optimizations and an explicit RTL stack. Capturing closures use `cfrt_lisp_vm_capture`. See `examples/lisp/`. |
| **Lean model output** | **Experimental** | `--lean` (any frontend) | Emits a checkable Lean mirror of the compiled IR (combinational subset, fail-closed) with GENERATED/HUMAN regions so proofs survive regeneration; `--lean-check` elaborates and axiom-audits before publishing. The model describes the IR, not a proof about the source. [Guide](docs/lean-output.md) |
| **19 Legacy Micro-Languages** | **Experimental** | `.go`, `.js`, `.java`, `.php`, `.bas`, `.fs`/`.fth`, `.jl`, `--lang=microlua`, `.r`, `.f90`, `.pas`, `.cpp`, `.cs`, `.nim`, `.chpl`, `.odin`, `.d`, `--lang=microada`, `.mojo` | Best-effort numeric/HLS translators (`src/micro/`), verified by `tests/frontends/micro/test_micro_samples.py` and `tests/frontends/micro/test_micro_conformance.py` (55/55). [Matrix](docs/M10_RELEASE_READINESS.md) |
| **DYNAMO** | **Experimental** | `.dyn`, `.dynamo` / `--lang=dynamo` | DYNAMO II/III system-dynamics decks: level/rate/aux/constant/table cards, `SPEC`, `PRINT`/`PLOT`, multi-run `RUN`/`EDIT` models, `SMOOTH`/`DELAY3`/`DLINF3`/table functions. Runs World2 and World3; `--dynamo-run`, `SELECT` and `INCLUDE` split large decks for cfpkg. [Guide](docs/dynamo.md) |

See the [Java source guide](docs/micro-java.md) for examples and limitations,
and [Reusing the JCL](docs/jcl-reuse.md) for what hosting or linking an
existing Java class library would take.

Build a single frontend with e.g. `make FRONTENDS=rust`, `make FRONTENDS=vala`, `make FRONTENDS=v` or `make FRONTENDS=holyc`.

HolyC runs `#exe` blocks as native code during compilation, including when
emitting an object or cross-compiling. Compile only trusted HolyC sources
and includes. Try `./cfabric examples/holyc/squares.HC` and `make test-holyc`.

For untrusted sources of any language, `--safe` compiles without executing
the program or compile-time blocks, spawning host tools, reading the
environment, or reading outside the input roots (`--safe-root` adds more).
See [`docs/safe-compile.md`](docs/safe-compile.md).

---

## Performance Snapshot

![Compile latency and runtime normalized to clang -O3](docs/images/benchmark.svg)

Across 20 C99 benchmarks on Apple Silicon ARM64 ([`bench/benchmark_vs_clang.py`](bench/benchmark_vs_clang.py)):
- **Geometric mean compile latency (wall-to-wall `-c`)**: **5.46 ms** (vs. **9.2 ms** TinyCC, **35.0 ms** Clang `-O0`, **64.2 ms** Clang `-O3`).
- **Geometric mean runtime**: **3.18× faster than TinyCC**, **99.5% of `clang -O3`**.

Historical results for the former C99 emitter across 15 unmodified `no_std` **Rust** benchmarks vs. `rustc 1.100.1 -O` ([`bench/bench_rust_vs_rustc.py`](bench/bench_rust_vs_rustc.py)):
- **Compile latency (`-o`, self-contained Mach-O/ELF)**: **5.3–6.9 ms** (**15–20× faster** than `rustc -O` `102–118 ms`), **48 KB** binaries vs. **426 KB**.
- **Runtime (5-run median, 15/15 byte-for-byte match)**: **10/15 beat `rustc -O`**, **12/15 ≤ 1.11×**. See [`docs/rust.md`](docs/rust.md).

**C vs Rust matrix** on the five flagship examples in `examples/c/` and their Rust ports in `bench/rust/` ([`bench/bench_c_vs_rust.py`](bench/bench_c_vs_rust.py), [`docs/performance.md`](docs/performance.md) §5.7):
- **C (CFabric vs Clang `-O3`)**: **0.86×** runtime geomean (0.67–1.05× per example).
- **Rust (CFabric vs `rustc -O`)**: compiles **10.0× faster** (16.6 ms vs 165.1 ms `-o`) with **0.21×** binary size (92 KB vs 443 KB); runtime is currently **13.0×** behind `rustc -O` on these call-heavy examples (the Rust frontend's per-call unwind handler), while all engines match the C stdout byte-for-byte.

See [`docs/performance.md`](docs/performance.md) for the complete ARM64, x86-64, RISC-V 64, and WebAssembly tables.

---

## Four Ways to Use CFabric

### 1. Standalone C99 JIT & Native Compiler
```sh
./cfabric examples/c/sudoku.c                   # compile & JIT in ~6 ms
./cfabric --stats examples/c/raytracer.c        # print IR/pass/timing stats
./cfabric -o app main.c util.c --jobs 8         # parallel native build
```
Includes real-world demos: **Doom** ([`docs/doom.md`](docs/doom.md)), **TIGR** (`examples/c/tigr`), **1987 Juggler** (`examples/c/juggler`), and **SQLite 3.55** (`make test-sqlite`, [`docs/sqlite.md`](docs/sqlite.md)).

For C programs using `<curl/curl.h>`, install the libcurl development files.
Select executable output before the source and put libraries after it.
In JIT mode, arguments after the source go to the program, so use `--pkg`
before the source to load the library.

```sh
./cfabric -o app main.c -lcurl
./cfabric --pkg libcurl main.c
```

Use `-` to read one source file from standard input. A pipe or redirected
file also works without the final `-` when no input file is named. The default
frontend is C. Select TypeScript with `--lang=ts` or `-x ts`.

```sh
printf '%s\n' 'int main(void) { return 42; }' | ./cfabric -
printf '%s\n' 'console.log("Hello World");' | ./cfabric --lang=ts -
printf '%s\n' 'console.log("Hello World");' | ./cfabric --lang=ts --target=i386-dos --stats -o hi.exe -
```

The compiler reads until EOF. To send input to a running program instead,
compile from a file or use `-e` and leave stdin for the program.

#### Debugging native code

Source debugging is off by default. Put the options before the input file.

```sh
./cfabric -g -o app main.c
./cfabric --debug-file=app.debug -o app main.c
./cfabric -g -c -o fib.o examples/micro/python/fib.py
```

`-g` embeds DWARF v4 line tables and function ranges in ELF or Mach-O output.
`--debug-file=PATH` implies `-g` and puts the DWARF in a separate file.
`-g0` cancels either option. All frontends emit original source locations
(including the generated-C MicroWren and micro frontends, TypeScript, and the
direct-IR frontends). Optimization stays enabled, so a line may have multiple
addresses or no code. Local variables and types are not emitted.

* With `-c`, the separate file is a matching relocatable object with debug
  sections and relocations. Use the debug object when linking with symbols.
* Executables and shared libraries use the system linker. On ELF hosts
  split output uses `objcopy` and a GNU debug link. On macOS, `dsymutil`
  resolves the linked addresses. Separate output is a flat Mach-O dSYM
  that LLDB can load with `target symbols add app.debug`.
* Bare-metal ELF kernels support both modes. Raw ARM64 kernels require
  `--debug-file=PATH` and produce an ELF companion at the kernel load address.

JIT execution and non-native output formats (Verilog, wasm, JVM, GPU) do not
emit DWARF. Hosted `--exe` builds that use the internal in-process linker
forward the line table through the object/snapshot merge paths; the x86-64
fused Wren-native/C CORE translation-unit path does not emit DWARF.

### 2. Embeddable Micro-JIT (`libcfabric`) & Meson Image Library
```c
#include "cfabric.h"
// Compile C99 in-process and call native function pointers with zero wrapper overhead
```
For position-independent mapped images without CLI/experimental frontends, build with [`meson.build`](meson.build) (`include/cf_image.h`).

### 3. Verilator-Clean FPGA HLS (`--verilog`)
```sh
./cfabric --verilog -o accel.v tests/programs/03_dsp_fusion.c
./cfabric --verilog --tb -o vga_bars.v examples/fpga/mimas_v2/vga_bars.rs
```
- Infers exact `[W-1:0]` port, register, and wire widths (`1`–`64` bits) and shares a multi-cycle restoring `ST_DIV` divider (`--verilog-comb-div` for single-cycle).
- Guards simulation `$display` calls with `` `ifndef SYNTHESIS `` and honors `#pragma cf hls kernel|pipeline|unroll`.
- Verified with `tests/backends/fpga/test_fpga_hls.py` (Verilator + Mimas V2 VGA 640×480 color bars + `yosys synth_xilinx -family xc6s`) and `tests/backends/fpga/test_fpga_synth.py` (4/4 passing `nextpnr-ice40 --up5k`).

### 4. Bare-Metal Kernels (`--bare-metal`)
```sh
./cfabric --bare-metal --arch=arm64 -o cos_arm64.bin examples/c/cos_kernel_arm64.c
./cfabric --bare-metal --arch=x64   -o cos_x64.elf   examples/c/cos_kernel_x64.c
./cfabric --bare-metal --arch=rv64  -o cos_rv64.elf  examples/c/cos_kernel_riscv64.c
./cfabric --bare-metal --arch=arm32 -o cos_arm32.elf examples/c/cos_kernel_arm32.c
```

---

## The Generated Code, Drawn

| Composition (`gb_netlist.svg`) | Wiring (`gb_netlist_graph.svg`) |
| :---: | :---: |
| ![Game Boy netlist by node kind](docs/img/gb_netlist.svg) | ![Game Boy netlist graph](docs/img/gb_netlist_graph.svg) |

Interactive, dependency-free netlist viewers can be generated from `--netlist` output:
```sh
make netlist-graph && open docs/netlist/gb_netlist.html
make doom-graph DOOM_SRC=/path/to/doomgeneric && open docs/netlist/doom.html
```

---

## Testing & Verification

```sh
make CC=clang check            # -Wall -Wextra -Werror build
make test-portable             # portable differential & regression suites
make test-par                  # full macOS matrix (concurrent)
make test-selfhost             # the compiler compiles its own sources
make test-bsd-vm               # optional: boot BSD ELF images under QEMU
make test-elf-vm               # optional: boot Linux ELF images under QEMU
make golden-check              # verify IR/Verilog/Wasm corpus unchanged
make test-c-testsuite          # optional external c-testsuite single-exec (needs network)
make test-compiler-test-suite    # optional external Fujitsu C suite (needs network)
python3 tests/backends/fpga/test_fpga_hls.py # C + Tier-1 Micro + Mimas V2 VGA HLS suite
python3 tests/backends/fpga/test_fpga_synth.py # Yosys synth_ice40 + nextpnr-ice40 --up5k
```

See [`docs/architecture.md`](docs/architecture.md), [`docs/parallelism.md`](docs/parallelism.md), [`docs/compile-parallelism.md`](docs/compile-parallelism.md), [`docs/copy-and-patch.md`](docs/copy-and-patch.md), [`docs/c-testsuite.md`](docs/c-testsuite.md) and [`docs/compiler-test-suite.md`](docs/compiler-test-suite.md) for external C conformance suites, and [`docs/bsd-vm.md`](docs/bsd-vm.md) / [`docs/elf-vm.md`](docs/elf-vm.md) for compiler internals and the BSD/Linux VM runtime suites.

## License

[MIT](LICENSE)
