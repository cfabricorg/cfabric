# RISC-V 64-bit (RV64IMAFD / LP64D) Backend — Plan & Progress Tracker

**Goal:** make CFabric Tri-ISA (ARM64 + x86-64 + RV64) without losing its zero-`malloc`, zero-dependency, single-binary design.
**Decisions (confirmed):** baseline profile is universal `RV64IMAFD` (RV64GC). Flags are `--arch=rv64` and `--arch=riscv64` (also `--arch=riscv`). `--zbb` opts into the Zbb extension (`cpop`/`ctz`); the rest of Zba/Zbb and RVV 1.0 remain a later phase.
**Test vehicle:** `qemu-system-riscv64` 11.1.3, bare-metal only: `qemu-system-riscv64 -M virt -bios none -nographic -kernel x.elf`. No RISC-V cross-compiler and no `qemu-riscv64` user-mode emulator is required (or installed).

> **Status (2026-11-28): Phase A, B and C are complete and verified.** The backend builds at zero warnings, the full existing suite still passes, the bare-metal RV64 kernel boots under QEMU, 24 differential checksum kernels produce results identical to `clang -O2`, and the backend has been benchmarked head-to-head against GCC 16.2 and Clang 23 (see section 5 and `docs/performance.md` §4).

---

## 1. Progress checklist

### Phase A — plumbing (done, verified)
- [x] `src/cfabric_ir.h`: `ARCH_RV64 = 2`, RISC-V `HOST_ARCH` detection (`__riscv && __riscv_xlen == 64`), `cf_bitstream_emit_rv64()` and `cf_bm_rv64_write_elf()` prototypes.
- [x] `src/runtime.c`: `__builtin___clear_cache` for `__riscv` hosts; dispatch to the RV64 emitter.
- [x] `src/c_lexer.c`: defines `__riscv` and `__riscv_xlen=64` for the RV64 target.
- [x] `src/main.c`: `--arch=rv64|riscv64|riscv`, `--zbb`, `arch_label()`, RISC-V ABI register names in `--netlist`, 32-bit word dump for `--disasm`, RV64 `--bare-metal` path, updated usage text.
- [x] `src/pnr.c`: RV64 dual-bank partition.
  - 11 callee-saved int flops: `s1`, `s2..s11`.
  - 12 callee-saved FP flops: `fs0..fs1`, `fs2..fs11`.
  - Combinational pool: `t3..t6` + `a4..a7` (int), `ft3..ft7` + `ft8..ft11` (FP).
  - Emitter scratch: `t0..t2` and `ft0..ft2`.
  - Coalescing across calls is treated like ARM64 (all flops are callee-saved).
- [x] `src/opt.c`: RV64 inline register limit (11) and LICM budgets (int < 10, FP < 11).
- [x] `src/c_synth.c`: `try_synth_simd_for()` returns false for RV64 (no vector unit in the baseline).
- [x] `Makefile`: adds `bitstream_rv64.c` and `bm_rv64.c` to `CORE_SRCS`, runs `tests/backends/rv64/test_rv64_qemu.py` from `make test`, Tri-ISA header comment.

### Phase B — backend (done, verified)
- [x] `src/bitstream_rv64.c`: R/I/S/B/U/J/R4 encoders and the full opcode lowering. Every opcode the ARM64 emitter handles is covered except the 128-bit SIMD `OP_V*` set (intentionally unavailable); the `default:` case now calls `cf_die` instead of silently emitting nothing.
- [x] `src/bm_rv64.c`: ELF64 `EM_RISCV` writer with an M-mode boot stub.

### Phase C — build, test, document (done)
- [x] **Build** with `make all x64` at zero warnings under `-O2 -Wall -Wextra -std=c99` (the unused `rv_ori` helper that triggered the last `-Wunused-function` warning was removed).
- [x] Confirm the existing suite still passes: `make test` → 15/15 ARM64, 15/15 x86-64, libcfabric, Verilator lint, QEMU ARM64 + x86-64 boot. No behaviour change on the other two ISAs.
- [x] `examples/c/cos_kernel_riscv64.c`: NS16550A UART at `0x10000000`, `cpu_poweroff()` via the SiFive Test Finisher, prints `CFabric RISC-V 64-bit Kernel booted!` and `sum=5050`.
- [x] `tests/backends/fpga/test_verilog_and_bm.py`: `test_bare_metal_rv64()` — ELF class/magic, `EM_RISCV` (243), entry `0x80000000`, `EF_RISCV_FLOAT_ABI_DOUBLE` (4), QEMU boot, serial output check.
- [x] `tests/backends/rv64/` + `tests/backends/rv64/test_rv64_qemu.py`: see section 3.
- [x] Binary size check (`-Oz`, `-Os`, `-O2`, stripped), compared with the pre-RV64 baselines.
- [x] Update `README.md`, `docs/architecture.md` and `docs/performance.md` (Tri-ISA wording, sizes, RV64 register partition, lowering notes).
- [x] Hardening: link-time `cf_die` guards for code+pool overruns past the string pool, string pool past the data arena, data arena past the stack top, and a boot-stub length assertion (`p <= 0x78`).

### Phase D — optional follow-ups
- [x] **Cost-aware if-conversion on RV64** (biggest measured win, implemented): RV64IMAFD has no conditional select, so netlist if-conversion (`if/else` diamond → branchless `OP_MUX`) is now disabled for this target in both `c_synth.c` and `opt.c::pass_if_convert`, and the remaining `?:` nodes (`OP_MUX`, `OP_MUX_CMP_IMM`, `OP_MUX_TST1`) lower to a 2–3 instruction branch (`rv_select_br`) instead of the 5-instruction XOR mask. Only the taken arm is materialised. Measured: **Collatz 129.5M → 90.1M instructions (−30%)**, **Merge Sort 49.9M → 38.9M (−22%)**, RV64 geomean 33.3M → 31.1M, and vs the references 1.27× → 1.18× (Clang `-O2`) / 1.47× → 1.38× (GCC `-O2`). One regression: the example-level raytracer +4% (its 3-variable FP diamond stays in Flip-Flops when if-converted but is flushed by the branching form).
- [x] **`Zbb` `cpop`/`ctz`** behind `--zbb` (also `--arch=rv64_zbb`/`rv64-zbb`): 1 instruction instead of the 24-instruction SWAR `popcount` / 26-instruction `ctz`, and `__riscv_zbb` is defined for the source. A `popcount`+`ctz` probe drops from **12.00M to 3.59M instructions (−70%)**, now below the ARM64 build of the same source (4.60M); Sudoku MRV −18%. The 24-kernel differential suite runs in both profiles with bit-identical checksums (including `ctz(0) = 64`), and QEMU needs `-cpu rv64,zbb=true`. The *relative* gap to GCC/Clang is unchanged because they use `cpop` too.
- [x] **Remaining `Zba`/`Zbb` ops** (`sh1add`/`sh2add`/`sh3add` for scaled
  addressing and shift-add fusion, `min`/`minu`/`max`/`maxu` branchless
  clamps): `emit_rv_mem_op` folds scaled-index address formation and
  `OP_DSP_ADD_SHL` folds to one `shNadd`; integer `OP_MUX` over a single-use
  same-arm `OP_CMP` folds to one `min`/`max` (all behind `--zbb`, byte-verified
  against `llvm-mc`). Measured on `--zbb`: **Collatz 90.10M → 86.53M (−4%)**,
  **Merge Sort 38.77M → 30.77M (−21%, now beating GCC `-O3`)**,
  **Quick Sort 20.43M → 16.35M (−20%, now beating all four references)**,
  **Sudoku DLX+FC 53.00M → 45.15M (−15%)**, geomean 29.66M → 26.56M (−10%),
  vs Clang `-O2` 1.128× → **1.020× (parity)**.
  A swapped-operand bug in the first version (`(rs1<<N)+rs2` instead of
  `rs1+(rs2<<N)`, caught by differential + bare-metal probes, verified against
  GCC's own `sh1add a0,a1,a0` emission for `a+(b<<1)`) is fixed; the
  byte-identical-assembly check alone could not catch it.
  Still open: `rev8`/`orc.b` (no IR producer yet — no `bswap` builtin — so no
  emitter cases were added rather than ship dead encoders).
- [x] **SWAR popcount/ctz mask cache** (implemented): `pass_recognize_bit_idioms`
  turns `while (m) m &= m-1` into `OP_POPCNT`, and the emitter's 64-bit SWAR
  sequence used to reload its four masks (`0x5555…`, `0x3333…`, `0x0f0f…`,
  `0x0101…`) with `auipc`+`ld` on every call. Cores that use
  `OP_POPCNT`/`OP_CTZ`/`OP_CLZ` without `--zbb` now materialise the four
  masks once in the prologue into reserved frame slots; each site is a single
  `ld` instead of an `auipc`+`ld` pair (−4 insns per site, +8 in the
  prologue). Measured: **Sudoku MRV 28.99M → 27.03M (−6.8%)**, **Sudoku
  DLX+FC 64.47M → 53.00M (−17.8%)**, merge/quick within noise, and a further
  −6.5% on the example raytracer / −8.5% on fib together with the FP
  const-fold on the same branch. All 24 differential checksums still match in
  all three profiles (rv64gc/rvc/zbb).
- [ ] Profile recipe used to find the above (much better than guessing): `qemu-system-riscv64 -M virt -bios none -nographic -icount shift=0 -kernel x.elf -d nochain,exec -D tb.log`, then histogram the guest PC field (`[.. /<pc>/ ..]`) and map it onto `riscv64-elf-objdump -D -b binary -m riscv:rv64 --adjust-vma=0x80000000` of the extracted PT_LOAD. Note the log covers pre-`main` stub work (e.g. .bss zeroing), which is outside the measured window.
- [x] **Emit RVC (compressed) instructions** behind `--density`: `c.addi/addiw/li/mv/add/sub/and/or/xor`, shifts, `c.ld/sd/lw/sw` and their `sp` forms, `c.addi16sp`/`c.addi4spn`, `c.j`/`c.beqz`/`c.bnez`, and `c.jr`/`c.jalr`. The 49 encoders are diff-tested against `llvm-mc` (`make test-rv64-enc`), the ELF advertises `EF_RISCV_RVC`, and the 24-kernel differential suite runs identically in both modes. Measured on the corpus: **−12.2% code bytes** (small kernels up to −28%); the remaining gap is mostly the register partition, which keeps only `s1`, `a4`/`a5` in the RVC-addressable `x8..x15` window (using more of that window is a separate allocator change).
- [ ] Collatz-style algebraic rewrites (GCC fuses the `3x+1` odd step with the following halving and unrolls by two), and general 2x loop unrolling, which together account for the remaining 1.92× on that benchmark.
- [ ] RVV 1.0 lowering of Brick #5 (`vsetivli`, `vle*.v`, `vfmacc.vv`, `vfredusum.vs`).
- [ ] Native RV64 Linux JIT test (needs real hardware or a Linux guest under QEMU).
- [ ] RV64 column in the benchmark harness (only worthwhile natively).
- [ ] Variadic FP arguments: LP64D puts FP varargs in integer registers, and there is no way to exercise it in bare-metal. Needs native RV64 Linux.
- [ ] Frameless leaf cores on RV64: `_emit_one_core_rv64` currently emits a frame even for leaf cores in the single-expression `-e` path, matching ARM64/x86-64 behaviour there, so this is a shared front-end attribute rather than an RV64 gap.

---

## 2. Design summary (what the code does)

| Area | Choice |
| :--- | :--- |
| ABI | LP64D. Integer args `a0..a7`, FP args `fa0..fa7`, return in `a0` / `fa0`. |
| Variadics | All variadic args go into integer registers (FP via `fmv.x.d` / `fmv.x.w`), then the stack. Unverified (no bare-metal printf). |
| Arg setup | `OP_ARG` nodes are buffered and flushed at the call by `flush_pending_args()`. It does a parallel move with cycle breaking via `t1`, because `a4..a7` are also in the combinational pool. |
| Frame | `[sp+0]=ra`, `[sp+8]=s0`, then saved `s*`, saved `fs*`, extra flops, spills, locals. Leaf functions with no frame emit only `ret`. |
| Constants | ±2 KB `addi`, ±2 GB `lui+addiw`, otherwise a deduplicated 8-byte literal pool loaded via `auipc+ld`. FP constants use `auipc+fld/flw`. `+0.0` is `fmv.d.x zero`. |
| Branches | One `B`-type instruction (±4 KB) in small cores (≤260 live nodes). Larger cores use inverted-branch plus `jal` (±1 MB). Out-of-range fixups abort loudly. |
| MUX | Real conditional branch for every type (RV64IMAFD has no `csel`), and netlist if-conversion is disabled so only the taken arm is computed. |
| FP | `fadd/fsub/fmul/fdiv/fsqrt/fmin/fmax`, `fmadd` / `fnmsub` for the DSP ops, `fsgnj*` for neg/abs, `feq/flt/fle`, `fcvt.*` (RTZ for FP→int), inline `OP_FFLOOR`. |
| popcnt / ctz | Portable SWAR sequences by default. `ctz(x) = popcnt((x & -x) - 1)`, which gives 64 for 0. Under `--zbb`: one `cpop` / `ctz` instruction each. |
| Bare-metal | M-mode stub at `0x80000000`. It parks other harts, sets `mstatus.FS`, sets `sp=0x81000000`, zeroes globals at `0x80200000`, runs init and `kmain`, then writes `0x5555` to the SiFive Test Finisher at `0x100000`. Code starts at `0x80000080`; strings at `0x80180000`. |

## 3. Verification (how it is proven)

1. **Build:** `make clean && make all x64` → zero warnings.
2. **Regression:** `make test` → full pass; no behaviour change on ARM64 or x86-64.
3. **Smoke compile:** `tests/backends/rv64/test_rv64_qemu.py` compiles all 15 files in `tests/programs/` with `--arch=rv64 --stats` (15/15, 392 B – 4824 B of code).
4. **Bare-metal boot:** `tests/backends/fpga/test_verilog_and_bm.py::test_bare_metal_rv64` boots the ELF and checks the serial output.
5. **Differential execution in QEMU:** `tests/backends/rv64/rv64_bodies.h` holds 24 deterministic checksum kernels. The same header is compiled by CFabric into a bare-metal RV64 ELF (output over the NS16550A UART) and by `clang -O2` for the host (output over `printf`); the outputs must match byte for byte. **24/24 match**, and the suite is run twice — once for RV64GC and once for RV64GC+Zbb (`--zbb`, `-cpu rv64,zbb=true`) — with identical checksums. Coverage:
   - arithmetic, shifts, 32/64-bit wraparound, signed/unsigned division and remainder
   - division by constants (the Granlund-Montgomery `SMULH` strength-reduction path)
   - MUX/ternary, loops, nested loops, `break`/`continue`, recursion, self tail calls
   - `&local`, structs, unions, arrays of structs, pointer arithmetic, flat index math
   - f32/f64, FMA, `fmin`/`fmax`/`sqrt`/`floor`/`fabs`, conversions in both directions, FP compares
   - `popcnt`/`ctz`, width extensions and truncation, 32-bit wraparound
   - globals with initializers (int, array, double), static function-local state, function pointers
   - 10 integer args (2 spill to the stack), 16 params with 10 int + 6 double, 11 live integers + 3 doubles across calls
   - Mandelbrot, Prime Sieve, Merge Sort, `switch` (dense/sparse/fallthrough), string literals and signed `char`
   - 64 KB `.bss` + 8 KB `.data` image (exercises the `data_used > 2047` boot-stub path)
6. **Disassembly spot-check:** `llvm-objdump` exists via `xcrun` but the Xcode build **has no RISC-V target**, so `--disasm` output is decoded with QEMU instead:
   ```sh
   qemu-system-riscv64 -M virt -bios none -nographic -kernel k.elf -d in_asm -D tb.log
   ```
   This prints every translated basic block (`auipc`/`addi`/`jal`/`bnez`/`fld`/…) and was used to confirm the boot stub and prologues.

## 4. Known deviations (pre-existing, **not** RV64 backend bugs)

Both items formerly listed here — `sizeof("string literal")` returning the
pointer size, and a `goto` to a label at the tail of a `for` body — are fixed
and covered by the differential suites (`tests/differential/run_tests.py`,
`tests/core/test_correctness_fixes.py`); they reproduce correctly on RV64 as well.

Also worth knowing (compiler limits, unrelated to RV64): up to 127
parameters/arguments (`MAX_CALL_ARGS`; 8 integer + 8 FP live in registers, the
rest spill to the stack), and the switch dispatch table holds at most 4096
case intervals before falling back to the linear chain
(`CF_SWITCH_MAX_TREE_CASES`). Multi-dimensional array subscripting, row-pointer
parameters (`int (*m)[N]`) and pointer-to-array decay are fully supported
(`tests/frontends/c/test_2d_arrays.py`, `tests/core/test_correctness_fixes.py`); arrays of
row pointers (`int (*a[N])[M]`) are not. An un-declared libc call
(no `#include`) is rejected with a diagnostic — implicit declarations cannot
be lowered correctly on any target; kernel 16 pins the `stdlib.h` FFI surface.

## 5. Head-to-head comparison (verified)

`make bench-rv64` (`bench/rv64/`) compiles the nine `benchmark_vs_clang.py` kernels for CFabric, `riscv64-elf-gcc` 16.2 and Clang 23 (`-O2`/`-O3`), boots each on `qemu-system-riscv64` and counts **instructions retired** in-guest from `mtime` under `-icount shift=0` (1 tick = 100 instructions, deterministic and validated against hand-counted loops).

- Instructions retired (geomean): **CFabric 31.12M**, GCC `-O2` 22.62M / `-O3` 21.28M, Clang `-O2` 26.30M / `-O3` 25.80M → CFabric is **1.18× Clang `-O2`** and **1.38× GCC `-O2`**, and **wins Prime Sieve outright** (14.15M vs 14.99M for GCC `-O3`).
- Image bytes (geomean): CFabric 3,676 vs GCC `-O2` 979 / `-O3` 2,255, Clang `-O2` 1,414 / `-O3` 1,905. The fixed 128-byte M-mode stub and the per-module literal pool dominate the small kernels; CFabric is smaller than GCC `-O3` on Sudoku DLX+FC.
- Compile+link: **3.7 ms** vs 78.6 ms (GCC `-O2`) and 222.8 ms (Clang `-O2`).
- All five engines produced **bit-identical checksums on 9/9 benchmarks**, which additionally cross-validates this backend against two independent compilers.

The five **example programs** were benchmarked the same way: 1.21×–1.78× of the best GCC/Clang RV64 build on instructions retired (Quick Sort closest at 1.21×, raytracer furthest at 1.78×), 7.8–12.2 ms compile time, and byte-identical output for all five. See `bench/examples_matrix.py` (`make bench-examples`).

With `--zbb` (`-march=rv64gc_zbb` for the references) a `popcount`+`ctz` probe drops from 12.00M to **3.59M** instructions (−70%), i.e. below the ARM64 build of the same source; the 9-kernel geomean moves 31.12M → 30.44M. The *relative* gap is unchanged because GCC and Clang also emit `cpop` in that profile.

The full tables and caveats (instructions ≠ cycles; QEMU TCG; no TinyCC for RISC-V) live in [`docs/performance.md`](../docs/performance.md).

## 6. Untested / unreachable by construction

- **Native RV64 Linux JIT**: compiled in on RV64 hosts (`HOST_ARCH == ARCH_RV64`), but cannot be executed here.
- **Variadic calls with FP arguments**: needs real `printf`-style externs, i.e. native RISC-V Linux. Note that FP *stack* arguments are unreachable anyway: LP64D has 8 FP argument registers and the front end caps calls at 16 arguments, so 8 int + 8 FP always fits in registers.
- **Branch ranges beyond ±4 KB / ±1 MB**: guarded by explicit `cf_die` checks, not exercised.
- **RVV, and the remaining Zba/Zbb ops** (`sh1add`/`sh2add`/`sh3add`, `min`/`max`, `rev8`): not implemented (see Phase D). The `cpop`/`ctz` half of Zbb *is* implemented behind `--zbb` and is covered by the differential suite in both profiles.

## 7. Binary size

Stripped `cfabric` (all targets in one binary, `cc -std=c99 -Wall -Wextra`, then `strip`):

| Build | Before RV64 (`HEAD~`) | After RV64 |
| :--- | :---: | :---: |
| `-Oz` | 197 KB | **213 KB** |
| `-Os` | 261 KB | **293 KB** |
| `-O2` | 341 KB | **374 KB** |

The +16…+33 KB is the third backend (`bitstream_rv64.c`, 1.6 KLOC) plus the RV64 ELF writer, and is reflected in `README.md`, `docs/architecture.md` and `docs/performance.md`.

## 8. Reproducing the RV64 work

From the repository root:

```sh
make clean && make all                # zero warnings
make test                             # macOS gate (includes the RV64 suite)
make test-portable                    # Linux gate
python3 tests/backends/rv64/test_rv64_qemu.py       # 32-program smoke + 24-kernel differential
make bench-rv64                       # CFabric vs GCC vs Clang, bare-metal under QEMU
./cfabric --arch=rv64 --netlist --disasm -e 'int add(int a,int b){return a+b;}'
./cfabric --bare-metal --arch=rv64 -o /tmp/k.elf examples/c/cos_kernel_riscv64.c
qemu-system-riscv64 -M virt -bios none -nographic -kernel /tmp/k.elf
```

Related: the register partition and lowering choices are in
[`architecture.md`](architecture.md) §4.
