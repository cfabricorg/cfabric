# CFabric — Milestone 1: Repository Audit and Baseline

## 1. Executive Summary
- **Baseline**: `main` at commit `53f40c331965953df84189d596fd5477782a2391` (`53f40c3`). Working tree is clean except for an untracked `obj_dir/` directory from prior Verilator runs.
- **Build & Core Tests**: Clean build (`make clean && make CC=clang -j4`) succeeds with exit code `0` (two macOS `ld` `__DATA,__common` alignment warnings). `make test-portable CC=clang` passes (exit `0`), `tests/frontends/micro/test_micro_samples.py` passes `20/20`, and `tests/frontends/micro/test_micro_conformance.py --sim` passes `11/11`.
- **Key Finding (Verilog Validation Gap)**: While native execution of `examples/micro/zig/sum_sq.zig` prints `385`, `cfabric --verilog --tb` generates a `tb_main` testbench that prints `RESULT=0` (the `int main()` return code) and exits via `$finish`. `tests/frontends/micro/test_micro_conformance.py --sim` only checks that Verilator exits `0`, so **numerical equivalence between native execution and FPGA Verilog simulation is not currently verified**.

---

## 2. Architecture Map

| Layer | Key Files | Role |
|---|---|---|
| **CLI & Driver** | `src/main.c`, `src/api.c`, `src/link_api.c`, `src/runtime.c` | CLI argument parsing, `--lang` / `--verilog` / `--tb` / `--arch` dispatch, library API, and runtime support. |
| **C99/Fab Frontends** | `src/frontend/c_lexer.c`, `c_decl.c`, `c_synth.c`, `c_virtual_headers.c`, `fab_lexer.c`, `fab_synth.c` | C99/C11 lexing, declaration parsing, and synthesis into Circuit Netlist IR. |
| **Micro-Language Frontends** | `src/micro/micro_common.{h,c}` + 20 translators (`micro_python.c`, `micro_rust.c`, `micro_go.c`, `micro_js.c`, `micro_java.c`, `micro_php.c`, `micro_basic.c`, `micro_forth.c`, `micro_julia.c`, `micro_lua.c`, `micro_r.c`, `micro_fortran.c`, `micro_pascal.c`, `micro_cpp.c`, `micro_csharp.c`, `micro_vala.c`, `micro_zig.c`, `micro_nim.c`, `micro_matlab.c`, `micro_chapel.c`) | 2,110 LOC total. Line-oriented text-to-C99 translators emitting C99 source fed into `c_synth.c`. |
| **Circuit Netlist IR & Opt** | `src/ir/cfabric_ir.h`, `src/ir/opt.c`, `src/ir/pnr.c`, `src/ir/netlist_dump.c` | Flat 16-byte Circuit Netlist IR (`MAX_NODES=65534`, `MAX_CORES=4096`, `MAX_LOCALS=512`), optimization passes, place-and-route, and netlist dumping. |
| **Native & Wasm Backends** | `src/arch/bitstream_{arm64,x64,rv64,xtensa,wasm}.c`, `bm_*.c`, `coff_x64.c`, `pe_x64.c`, `cf_elf.h`, `cf_macho.h` | Direct machine-code / Wasm emission and object/executable packaging. |
| **GPU Backends** | `src/gpu/gpu_emitter.c`, `gpu_runtime.c`, `gpu_metal.c`, `gpu_autoloop.c` | Metal/MSL, CUDA/PTX, and HIP/ROCm kernel emission and execution. |
| **FPGA Verilog Backend** | `src/fpga/verilog.c` | 2-process FSMD Verilog-2001 HLS emitter (`--verilog`) and Verilator-clean testbench generator (`--tb`). |
| **Tests & CI** | `tests/`, `examples/micro/`, `.github/workflows/{ci,nightly,release}.yml` | Differential C suite, GPU/GameBoy/Juggler/tooling/link suites, `test_micro_samples.py`, `test_micro_conformance.py`. |

---

## 3. Build and Test Results

Environment: macOS (`arm64-apple-darwin27.2.0`), `Apple clang version 21.0.0`, `Python 3.15.2`, `Verilator 5.054 2026-11-01`.

| Command | Exit Code | Result / Notes |
|---|---|---|
| `make clean && make CC=clang -j4` | `0` | Built `cfabric` and `libcfabric.dylib`. 2 linker warnings: `ld: warning: reducing alignment of section __DATA,__common from 0x8000 to 0x4000 because it exceeds segment maximum alignment`. |
| `make test-portable CC=clang` | `0` | All portable suites passed. Skips observed: `36_indirect_dispatch.c` (requires hosted ARM64/x86-64 computed goto), live CUDA/HIP GPU launch (no driver/hardware), Linux ARM64 ELF/native exe tests in `test_tooling.py`. |
| `python3 tests/frontends/micro/test_micro_samples.py` | `0` | `20/20` micro-language samples passed (native stdout `385` + Verilog generation/lint). |
| `python3 tests/frontends/micro/test_micro_conformance.py --sim` | `0` | `11/11` conformance kernels passed (`sum_sq`, `gcd`, `branch_abs` across Zig/Nim/MATLAB/Chapel). |

---

## 4. Backend Validation Results (`examples/micro/zig/sum_sq.zig` & Conformance)

- **Native**: `./cfabric -o /tmp/sum_sq_zig examples/micro/zig/sum_sq.zig && /tmp/sum_sq_zig` -> prints `385` (exit `0`).
- **Verilog + Testbench**: `./cfabric --verilog --tb -o /tmp/sum_sq_zig.v examples/micro/zig/sum_sq.zig` -> emits `main` module + `tb_main` testbench.
- **Verilator Simulation**: `tb_main` asserts `rst_n`/`start`, waits for `done`, and executes `$display("RESULT=%0d", result); $finish;`. Because `main()` returns `0` (the numerical answer `385` is printed via `std.debug.print` -> `printf`, not returned), **Verilator prints `RESULT=0` for all 11 conformance kernels**.
- **Testbench Check**: `tests/frontends/micro/test_micro_conformance.py --sim` only checks that `verilator` and the compiled simulation binary exit with `0`; it does **not** assert that the Verilog simulation computes `385`, `6`, or `42`.

---

## 5. Confirmed Bugs and Suspected Risks

### Confirmed Bugs / Gaps
1. **Verilog `--tb` & `--sim` do not verify numerical outputs** (`src/fpga/verilog.c`, `tests/frontends/micro/test_micro_conformance.py`): `tb_main` only displays `main`'s return value (`RESULT=0`), and `--sim` only checks process exit code `0`.
2. **Untracked `obj_dir/`** in repository root: Verilator leaves `obj_dir/` behind when invoked without a temporary directory or `--Mdir`.

### Suspected Risks & Architectural Debt
1. **Text-to-C99 translation in `src/micro/`**: All 20 micro-frontends (2,110 LOC) are line-based string translators rather than AST/typed-IR frontends, causing duplicated boilerplate and fragile edge-case handling.
2. **Integer width / signedness / overflow**: Micro-frontends commonly map types to `long long` (`i64`), masking language-specific width/overflow semantics.
3. **Floating-point & array/matrix coverage**: `tests/frontends/micro/test_micro_conformance.py` currently covers only 3 integer kernels (`sum_sq`, `gcd`, `branch_abs`) across 4 languages (Zig, Nim, MATLAB, Chapel).

---

## 6. Current Limitations
- Micro-language frontends support only small procedural/numerical subsets.
- FPGA Verilog backend does not synthesize `printf` output into testbench assertions; numerical verification requires returning the result from `main()` or adding a dedicated kernel harness.

---

## 7. Prioritized Improvements (for Milestone 2+)
1. **[High] Fix Verilog numerical verification**: Have conformance kernels return the computed value (or add a dedicated Verilog assertion/harness in `test_micro_conformance.py --sim`) so Verilator verifies `385`, `6`, `42` instead of `RESULT=0`.
2. **[High] Expand `test_micro_conformance.py` coverage**: Add `dot_product`, floating-point, signedness/overflow, and array-indexing kernels across all 20 micro-frontends.
3. **[Medium] Factor shared micro-frontend helpers**: Reduce duplication across `src/micro/*.c` and document exact supported subsets.
4. **[Low] Add `obj_dir/` to `.gitignore`** (or ensure Verilator always uses a temp `--Mdir`).

---

## 8. Exact Reproduction Commands
```sh
git rev-parse HEAD
make clean && make CC=clang -j4
make test-portable CC=clang
python3 tests/frontends/micro/test_micro_samples.py
python3 tests/frontends/micro/test_micro_conformance.py --sim
./cfabric -o /tmp/sum_sq_zig examples/micro/zig/sum_sq.zig && /tmp/sum_sq_zig
./cfabric --verilog --tb -o /tmp/sum_sq_zig.v examples/micro/zig/sum_sq.zig
```
