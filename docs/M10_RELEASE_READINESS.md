# CFabric v1.2.0 — Milestone 10 Release Readiness Report

## 1. Final Architecture Overview
CFabric is a zero-dependency C99 compiler, micro-JIT, and FPGA-HLS toolchain built around a **flat 16-byte FPGA circuit netlist IR** (`src/ir/`).

- **Frontends (`src/frontend/` first-class, `src/micro/` micro tier)**:
  - **First-class (`src/frontend/`)**: C99 + `libc` FFI, Fab, Vala, V, Typed Forth.
  - **Micro tier (`src/micro/`)**: direct-IR frontends Lisp, Swift and TypeScript (`src/micro/{lisp,swift,ts}/`), plus the legacy line-oriented C99/HLS translators (`src/micro/micro_*.c`). `micro_common.c` dispatches both direct-IR and C-lowering paths; `./cfabric --frontends` prints the tier/kind manifest.
- **Middle-End (`src/ir/opt.c`, `src/ir/pnr.c`)**:
  - Constant folding, CSE, DCE, LICM, load/store forwarding, alias analysis, function inlining, tail-call optimization, DSP fusion, and register allocation/PnR.
- **Backends (`src/arch/`, `src/gpu/`, `src/fpga/`)**:
  - **Native JIT & AOT**: ARM64 (`bitstream_arm64.c`), x86-64 (`bitstream_x64.c`), RV64 (`bitstream_rv64.c`, `rv64_enc.c`).
  - **Cross-Targets**: Windows x64 PE32+/COFF (`pe_x64.c`, `coff_x64.c`), WebAssembly (`bitstream_wasm.c`), Bare-Metal (`bm_*.c`), Xtensa LX6/LX7 (`bitstream_xtensa.c`, `xtensa_enc.c`).
  - **FPGA HLS**: Verilog-2001 RTL emitter (`src/fpga/verilog.c`) with FSM memory-op splitting (`OP_MEM_LD`/`OP_MEM_ST`) and testbench generation (`--verilog --tb`).

---

## 2. Supported Language Matrix

| Language | Status | Extensions / `--lang` | Documented Limitations |
| :--- | :--- | :--- | :--- |
| **C99 + `libc` FFI** | **Mature (Primary)** | `.c`, `.h` / `--lang=c` | Computed `goto` requires hosted ARM64 or x86-64 (`36_indirect_dispatch.c` skipped on other targets). |
| **Fab** | **Stable** | `.fab` / `--lang=fab` | Custom indentation-based syntax; see [`docs/fabric-language.md`](fabric-language.md). |
| **Python (Micro)** | **Experimental** | `.py` / `--lang=python` | Static/inferred numeric & control-flow subset; no dynamic objects, GC, exceptions, or stdlib. |
| **Rust (Micro)** | **Experimental** | `.rs` / `--lang=rust` | Numeric/HLS subset; no borrow checker, traits, enums, or Cargo/stdlib. |
| **Go (Micro)** | **Experimental** | `.go` / `--lang=go` | Numeric/HLS subset; no goroutines, channels, interfaces, or GC. |
| **JS (Micro)** | **Experimental** | `.js` / `--lang=js` | Numeric/HLS subset; no closures, prototypes, async, or DOM/Node APIs. |
| **TypeScript (Micro, direct IR)** | **Experimental** | `.ts` / `--lang=ts` | Typed subset with native FFI and JSON; no full TS/Node runtime. |
| **Lisp (Micro, direct IR)** | **Experimental** | `.lisp` / `--lang=lisp` | Reader/bytecode compiler, direct IR with explicit RTL stack; VM remains oracle/fallback for closures. |
| **Swift (Micro, direct IR)** | **Experimental** | `.swift` / `--lang=swift` | Int/Bool subset with S2 switch/enums/optionals/structs/tuples, S4a reference classes, S4b/S4c/S4d protocols, protocol properties, default methods and mutating value methods, S5b/S5c/S5d multi-instance queued actors with `async let`, S6a/S6b/S6c/S6d/S6e/S6f bounded `[Int]` arrays with parameters/returns, ranges, `for-in`, slices, `inout` element mutation and whole-array replacement with count write-back, dynamic members/methods, S7a/S7b/S7c/S7d/S7e ASCII `String` values with concatenation/comparison/prefix/suffix, substring search, ASCII case conversion, replacement, string `+=`, printing (native and simulation-only RTL), free-function parameters/returns, interpolation and `String(Int)`, S8a monomorphized generic free functions with inferred type arguments and recursive instances, S8b generic methods on concrete structs/enums/classes, S8c monomorphized generic structs/classes/enums, S8d protocol constraints and associated types, S9a/S9b String and `[Int]` method parameters/returns (including mutating and protocol defaults), S10a/S10b stored String/`[Int]` fields, enum payloads and protocol properties with value semantics, S11a optional String/`[Int]` values, S11b generic methods inside generic types, where equalities and associated-type inference, S12a nested optional aggregates (`String??`, `[Int]??`), S12b mutable field/optional-field lvalues with copy-on-write value semantics, S13a generic initializers on concrete/generic classes, S13b generic protocol requirements/defaults with monomorphized dispatch, and RTL memory lowering plus SCC RTL; swiftc oracle. |
| **Typed Forth (First-class)** | **Experimental** | `.tforth` / `--lang=tforth` | Stack/ownership-checked subset of its own language; direct IR and native paths. |
| **Java (Micro)** | **Experimental** | `.java` / `--lang=java` | See the [Java source guide](micro-java.md) for the current subset and limitations. |
| **PHP (Micro)** | **Experimental** | `.php` / `--lang=php` | Numeric/HLS subset; no dynamic arrays, OOP, or web runtime. |
| **BASIC (Micro)** | **Experimental** | `.bas` / `--lang=basic` | Numeric/HLS subset; structured loops/functions only. |
| **Forth (Micro)** | **Experimental** | `.fs`, `.fth` / `--lang=forth` | Stack-machine numeric subset; lowers stack ops to `OP_MEM_LD`/`OP_MEM_ST` (larger Verilog FSMs). |
| **Julia (Micro)** | **Experimental** | `.jl` / `--lang=julia` | Numeric/HLS subset; no multiple dispatch or dynamic types. |
| **Lua (Micro)** | **Experimental** | `.lua` / `--lang=lua` | Numeric/HLS subset; no tables/metatables or coroutines. |
| **R (Micro)** | **Experimental** | `.r` / `--lang=r` | Numeric/HLS subset; no dataframes or vectorized R stdlib. |
| **Fortran (Micro)** | **Experimental** | `.f90`, `.f` / `--lang=fortran` | Numeric/HLS subset; no array slicing/modules/stdlib. |
| **Pascal (Micro)** | **Experimental** | `.pas` / `--lang=pascal` | Numeric/HLS subset; no sets, objects, or units. |
| **C++ (Micro)** | **Experimental** | `.cpp`, `.cc` / `--lang=cpp` | Numeric/HLS subset; no templates, exceptions, RTTI, or STL. |
| **C# (Micro)** | **Experimental** | `.cs` / `--lang=csharp` | Numeric/HLS subset; no LINQ, GC, or .NET BCL. |
| **Vala** | **Experimental** | `.vala` / `--lang=vala` | Direct netlist frontend with struct methods, class construction, and typed POSIX/GLib calls. [Vala frontend](vala.md) |
| **Zig (Micro)** | **Experimental** | `.zig` / `--lang=zig` | Numeric/HLS subset; no comptime generics or tagged unions. |
| **Nim (Micro)** | **Experimental** | `.nim` / `--lang=nim` | Numeric/HLS subset; no macros, GC, or Nim stdlib. |
| **MATLAB (Micro)** | **Experimental** | `.m` / `--lang=matlab` | Numeric/HLS subset; no matrix broadcasting or toolboxes. |
| **Chapel (Micro)** | **Experimental** | `.chpl` / `--lang=chapel` | Numeric/HLS subset; no distributed locales/domains. |
| **Odin (Micro)** | **Experimental** | `.odin` / `--lang=odin` | Numeric/HLS subset; see [`docs/M9_ODIN_FRONTEND.md`](M9_ODIN_FRONTEND.md). |
| **D (Micro)** | **Experimental** | `.d` / `--lang=d` | Numeric/HLS subset; see [`docs/M9_D_FRONTEND.md`](M9_D_FRONTEND.md). |
| **Ada (Micro)** | **Experimental** | `.adb`, `.ads` / `--lang=ada` | Numeric/HLS subset; see [`docs/M9_ADA_FRONTEND.md`](M9_ADA_FRONTEND.md). |
| **Mojo (Micro)** | **Experimental** | `.mojo` / `--lang=mojo` | Numeric/HLS subset; see [`docs/M9_MOJO_FRONTEND.md`](M9_MOJO_FRONTEND.md). |

---

## 3. Compiler Target Matrix

| Target | Status | Execution / Verification | Notes |
| :--- | :--- | :--- | :--- |
| **ARM64 (AArch64)** | **Stable** | Native JIT & AOT (`38/38` + 1 skipped) | Primary development host (macOS Apple Silicon & Linux ARM64). |
| **x86-64 (SysV AMD64)** | **Stable** | Native JIT / Rosetta 2 slice | Full `make x64` support. |
| **RISC-V 64 (RV64IMAFD)** | **Stable** | QEMU (`39/39` smoke, `24/24` RV64GC, `24/24` RVC, `24/24` Zbb) | Bare-metal & Linux ELF. |
| **WebAssembly (`wasm32`)** | **Stable** | Differential fuzzer (`25/25` native vs wasm) | `--wasm` emitter. |
| **Verilog-2001 (FPGA HLS)** | **Stable** | Verilator (`55/55` conformance, `6/6` HLS) + Yosys (`4/4`) | `--verilog --tb`. |
| **Windows x64 (PE32+/COFF)** | **Stable** | Wine + `llvm-readobj` in CI | `--target=x86_64-windows`. |
| **Xtensa LX6/LX7 (ESP32)** | **Experimental** | QEMU (`36/36` default + `--density`) | 32-bit integer C subset only; no FP, i64, or ESP-IDF ABI. |

---

## 4. Verification & Conformance Results (v1.2.0)

| Suite | Command | Result |
| :--- | :--- | :--- |
| **Clean Build (`-Werror`)** | `make clean && make CC=clang check` | **PASS** (0 warnings, 0 errors) |
| **Core C99 Differential** | `python3 tests/differential/run_tests.py` | **38/38 passed, 1 skipped** (`36_indirect_dispatch.c`) |
| **IR Invariants** | `python3 tests/core/test_ir_invariants.py` | **PASS** (4/4 categories) |
| **Optimization A/B (`-O0` vs `-O2`)** | `python3 tests/core/test_opt_correctness.py` | **PASS** (11/11 passes, 2.65x `-O2` speedup on bench) |
| **Micro-Language Samples** | `python3 tests/micro/test_micro_samples.py` | **PASS** (20/20 native + FPGA Verilog) |
| **Micro-Language Conformance** | `python3 tests/micro/test_micro_conformance.py` | **PASS** (55/55 native + Verilator) |
| **Micro Direct-IR Q2 Conformance** | `python3 tests/micro/test_micro_q2.py` | **PASS** (diagnostics, oracle/RTL parity; missing hosts and TS RTL documented as SKIP) |
| **Fab Language Suite** | `python3 tests/frontends/fab/test_fab.py` | **PASS** (14/14 checks) |
| **FPGA HLS Suite** | `python3 tests/backends/fpga/test_fpga_hls.py` | **PASS** (6/6 kernels) |
| **Yosys FPGA Synthesis** | `python3 tests/backends/fpga/test_fpga_synth.py` | **PASS** (4/4 Verilator lint + Yosys synth) |
| **RV64 QEMU Oracle** | `python3 tests/backends/rv64/test_rv64_qemu.py` | **PASS** (`39/39` smoke, `24/24` GC, `24/24` RVC, `24/24` Zbb) |
| **Xtensa QEMU Oracle** | `python3 tests/backends/xtensa/test_xtensa_qemu.py` | **PASS** (36/36 default + `--density`) |
| **ASan + UBSan Sanitizers** | `make asan` + differential suites | **PASS** (`run_tests.py` 38/38+1 skip, `test_switch_dispatch.py` 4/4, `test_bulk_mem.py` 3/3) |
| **Differential Fuzzer** | `python3 tests/fuzz/fuzz_diff.py --cases 25` | **PASS** (25/25 cases, 50 target runs) |

---

## 5. Performance Benchmarks
Reproducible benchmarks are in [`benchmarks/results.json`](../benchmarks/results.json) (generated by `python3 benchmarks/run_benchmarks.py` on Apple M1, macOS arm64):
- **Compiler startup**: `3.674 ms`
- **`loop_licm_dsp`**: CFabric `-O2` internal compile `0.232 ms` (`parse` `0.042 ms`, `ir_gen` `0.058 ms`, `opt` `0.080 ms`, `codegen` `0.052 ms`), exec `10.905 ms` (vs Clang `-O2` compile `85.573 ms`, exec `5.393 ms`).
- **`prime_sieve`**: CFabric `-O2` internal compile `0.261 ms`, exec `4.218 ms` (vs Clang `-O2` compile `88.064 ms`, exec `4.510 ms`).

---

## 6. Known Limitations & CI Status
- **CI (`.github/workflows/ci.yml`)**: Covers `macos` (`make check`, `make test`, `make golden-check`), `sanitizer` (`make asan` + differential suites), `oracles` (`make test-oracles`), and `windows-target` (`make test-windows`).
- **Forth (`micro_forth.c`) Verilog Size**: `fs_sum_sq` generates ~109 KB Verilog because stack operations lower to `OP_MEM_LD`/`OP_MEM_ST`, and `src/fpga/verilog.c` splits basic blocks on every memory op.
- **Phase 2 memory/RTL work**: Swift now uses shared `cfrt_pool8_alloc`/`cfrt_block_copy8`/`cfrt_block_fill8` helpers and explicit trap paths; `src/fpga/verilog.c` de-duplicates call-result assignment emission and lowers `OP_BREAKPOINT`. Budget ceilings are checked by `make test-rtl-budgets` (`tests/performance/rtl_budgets.py`).
- **Phase 2 frontend/diagnostics work**: Swift is split into lexer/types/generics/lowering/expression/aggregate/statement/definition/diagnostic modules; shared micro diagnostics provide source excerpts (and optional column carets); `tests/fuzz/fuzz_micro.py` / `make test-micro-malformed` cover malformed inputs and deterministic mutations, including ASan/UBSan runs.
- **Phase 2 verification infrastructure**: Swift fixture corpus and fast/Verilator/Yosys tiers (`make test-swift`, `test-swift-rtl`, `test-swift-synth`, `test-swift-all`), parallel cached RTL/synthesis jobs under `build/test-cache/`, expanded Q2 multi-program Swift/Lisp/TypeScript oracle and RTL corpus, and native code-size/RTL/Verilog/LUT/BRAM budgets.
- **Computed `goto`**: `36_indirect_dispatch.c` is skipped on non-hosted/cross targets.


---

## 7. Initial-Phase Swift Exit Audit (Phase 3)

**Status: PASS.** The Swift initial phase (S1–S13b) is frozen at the Phase 2
boundary. This audit was run from a clean build; deferred language work remains
explicitly outside the subset.

### Frozen Swift surface
- S1–S7e: Int/Bool, control flow, switch/enums/optionals/structs/tuples,
  reference classes, protocols/properties/defaults/mutating value methods,
  actors/`async let`, bounded `[Int]` arrays/ranges/slices/`inout`, ASCII
  `String` values/methods/interpolation/printing.
- S8a–S8d: generic functions/methods/types, constraints, associated types.
- S9a/S9b: `String`/`[Int]` method parameters/returns.
- S10a/S10b: stored `String`/`[Int]` fields, enum payloads and protocol
  properties with value semantics.
- S11a/S11b: optional aggregate values, generic methods inside generic types,
  `where` equalities and associated-type inference.
- S12a/S12b: nested optional aggregates and mutable field/optional-field
  lvalues with copy-on-write semantics.
- S13a/S13b: generic initializers and generic protocol requirements/defaults
  with monomorphized dispatch.
- All verified against `swiftc -O` where host tools are available.

### Explicitly deferred (post-phase)
Unicode strings; live `ArraySlice` views; closures/ARC; standard-library
protocols (`Equatable`, `Comparable`, etc.); unbounded dynamic memory; generic
methods on actors; generic initializers on structs/actors; explicit method type
arguments; generic defaults over unresolved protocol associated types; full
Swift standard library/Foundation.

### Diagnostics and limits
- Shared structured micro diagnostic path (`src/micro/diag.c`): preserves
  `path:line: language: message`, appends the source excerpt and supports an
  optional column caret.
- Explicit diagnostics/traps: malformed/deep input (`SW_MAX_NESTING = 64`),
  integer-literal overflow, arena exhaustion (`OP_BREAKPOINT`; native trap, Wasm
  trap, RTL terminal result `-1`), static capacity checks.
- Central Swift limits: `SW_MAX_WIRES 32`, `SW_MAX_FIELDS 16`, `SW_MAX_TYPES 96`,
  `SW_MAX_STRUCTS 32`, `SW_MAX_ENUMS 32`, `SW_MAX_ENUM_CASES 32`,
  `SW_MAX_FUNCS 64`, `SW_MAX_GENERICS 16`, `SW_MAX_GEN_PARAMS 4`,
  `SW_MAX_GEN_INSTANCES 64`, `SW_MAX_GEN_TYPES 16`, `SW_MAX_CONSTRAINTS 4`,
  `SW_MAX_METHODS 16`, `SW_MAX_PROTOCOLS 8`, `SW_MAX_PROTO_METHODS 8`,
  `SW_MAX_ACTORS 4`, `SW_MAX_ARRAY 64`, `SW_MAX_STRING 64`, `SW_MAX_VARS 128`,
  `SW_MAX_BREAK 16`, `SW_ARENA_WORDS 512`, `SW_FIELD_ARENA_WORDS 16384`.

### Audit verification results
| Check | Result |
| :--- | :--- |
| `make check` (`-Werror` clean build) | **PASS** (~46s final build) |
| `make test-swift` (fast/oracle tier) | **PASS** (~84s; 78 fixture corpus + diagnostics/oracles) |
| `make test-micro-q2` | **PASS** — 17 passed, 1 skipped (TS RTL by design; ~24s) |
| `make test-micro-malformed` | **PASS** — 382 fixed/mutation cases (~3.3s) |
| `make test-lisp` | **PASS** — 13 checks (~40s) |
| `make test-rt` | **PASS** — 29/29 capability checks (~271s) |
| `make test-swift-rtl` (cold / cached) | **PASS** — 89.35s cold (4 workers) / 0.61s cached |
| `make test-swift-synth` (incl. budgets) | **PASS** — 291.66s cold |
| `make test-swift-all` | **PASS** (nightly/full tier; cache-aware) |
| ASan/UBSan (`make asan`) | **PASS** — build + quick native smoke; 1,522 malformed/mutation cases passed |
| Cross-target smoke | **PASS** — Swift scalar emitted valid Wasm magic; Swift aggregate `--exe` printed expected output |
| Source snapshots pre/post Phase 2 refactors | **IDENTICAL** emitted Verilog/native outputs |

### Measured resource costs (Phase 3 budgets)
| Fixture | IR nodes | Native code | Verilog lines / bytes | Verilator | Yosys | iCE40 LUTs | BRAM | cells |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `generic_protocol_rtl` | 542 | 2,064 B | 3,437 / 105,831 | 7.55 s | 12.31 s | 2,352 | 0 | 5,202 |
| `field_cow_rtl` | 243 | 1,024 B | 1,234 / 38,272 | 5.78 s | 3.48 s | 1,295 | 0 | 2,617 |

Budgets (`tests/performance/rtl_budgets.py`): nodes ≤ 900/400, native code ≤
4,096/2,048 B, Verilog lines ≤ 4,000/1,800, LUTs ≤ 12,000/6,000, Yosys and
Verilator ceilings; `make test-swift-synth` runs them alongside representative
synthesis.

### Residual known limitations
- Missing host tools (`swiftc`, Verilator, Yosys, TS host runtime) produce
  documented SKIPs, never failures.
- TypeScript has no RTL lowering (checked diagnostic).
- The full `test-swift-all` synthesis tier is intentionally separate/nightly;
  fast conformance (`test-swift` + Q2) runs in minutes.
- Forth HLS Verilog remains larger than Swift due to stack-memory lowering, as
  noted in section 6.
