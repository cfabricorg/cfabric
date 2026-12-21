# Heat Maps & Profile-Guided Optimization (PGO)

CFabric computes per-component and per-wire **execution heat** directly on its flat FPGA circuit netlist (`g_cf_node_heat[]`). The same heat model drives:

1. **Compiler diagnostics** (`--heatmap` and `--netlist` `heat=` / `cost=` annotations)
2. **Thermal circuit visualizations** (`tools/netlist_graph.py` and `tools/netlist_svg.py`)
3. **Heat-guided optimizations** (inlining in `src/opt.c` and Flip-Flop register pinning in `src/pnr.c`)
4. **Dynamic Profile-Guided Optimization** (`--profile-gen` / `--profile-use` on ARM64)

---

## 1. Quick Start: Static Heat Map

Run `--heatmap` on any C source file to print a per-IP-core summary table without executing the program:

```bash
./cfabric --heatmap --emit-only examples/c/sudoku_dlx.c
```

Each row reports:

| Column | Meaning |
|---|---|
| `IP Core` | C function (synthesized IP core) |
| `Nodes` | Post-DCE live netlist nodes |
| `MaxHeat` | Peak execution heat inside the core (`10^loop_depth` statically, or real iteration count under `--profile-use`) |
| `CritCost` | Latency-weighted cycle estimate: $\sum (\text{heat} \times \text{op\_latency})$, with a **+8 penalty on spilled nodes** (store + reload) |
| `Spills` | Spill-storage slots allocated in the core, i.e. values that had to be written to and reloaded from the frame. These are usually *wires* (short-lived operands), not C variables: measured across `bench/benchmark_vs_clang.py`, every core colours 100% of its Flip-Flop slots and the spills are combinatorials that ran out of registers |
| `HotSpills` | Spilled nodes at `heat >= 10` (register-allocation bottlenecks) |
| `HotCalls` | Un-inlined function calls at `heat >= 10` |
| `RegPressure` | Pinned Flip-Flops vs the ISA pool the allocator can actually colour (`int/budget_i fp/budget_f`). ARM64 reports `12i 16f` = x19..x28 + x15/x14 and d8..d15 + d16..d23 |

`CritCost` charges spills because a spilled value costs a store and a reload on top of its
own op. Without that term the model rated a 65-spill kernel at 10.5 ms as *cheaper* than a
1-spill kernel at 6.5 ms — i.e. it pointed the wrong way.

### Latency Weights (`CritCost`)
`cf_op_latency()` weights each netlist opcode by approximate hardware cycle cost so expensive operations stand out from 1-cycle ALU ops:
- `FDIV`, `FSQRT`: **14**
- `SDIV`, `UDIV`, `SMOD`, `UMOD`: **10**
- `CORE_CALL`, `EXTERN_CALL`, `CALL_IND`: **6**
- `MEM_LD`, `MEM_ST`, `VLOAD`, `VSTORE`: **4**
- `MUL`, `FMUL`, `FADD`, `FSUB`, `DSP_*`, `VMUL`, `VFMA`: **3**
- `LABEL`, `NOP`, `CONST`, `ARG`: **0**
- All other ALU/branch ops: **1**

---

## 2. Dynamic PGO Profiling (`--profile-gen` / `--profile-use`)

Static `10^d` heat cannot distinguish a 3-iteration loop from a 200,000-iteration loop. Dynamic PGO instruments every core entry and loop header on ARM64 with a lightweight 4-instruction counter bump and writes real execution counts to a plain-text `.cfprof` file.

### Step 1: Generate a profile
```bash
./cfabric --profile-gen=/tmp/sudoku.cfprof examples/c/sudoku_dlx.c
```

The generated `/tmp/sudoku.cfprof` file is human-readable:
```text
# CFabric PGO profile v1
CORE propagate_grid 1181
LBL propagate_grid 0 2003
LBL propagate_grid 1 162243
LBL propagate_grid 2 485760
LBL propagate_grid 3 486045
```

> **Label key.** An `LBL` ordinal counts *loop headers only*, not every label. It used to
> count every label, which made the key depend on how many straight-line labels a build
> emitted: as soon as heat-driven inlining changed the label layout between the training
> build and the optimized build, the counts landed on the wrong labels — usually on labels
> that are not loops at all, which silently disabled heat propagation. The map now prints
> its coverage, and unbound loops inherit their enclosing trip count:
> ```text
> [PGO] 7/11 loop headers bound to measured counts (unbound loops inherit their enclosing trip count)
> ```

### Step 2: Compile or inspect with real PGO heat
```bash
# Inspect the real PGO heat map
./cfabric --profile-use=/tmp/sudoku.cfprof --heatmap --emit-only examples/c/sudoku_dlx.c

# Run with PGO-guided inlining and Flip-Flop register pinning
./cfabric --profile-use=/tmp/sudoku.cfprof examples/c/sudoku_dlx.c
```

Example output on `bench/benchmark_vs_clang.py`'s 3-Body Orbit (200k steps):
```text
IP Core        | Nodes |  MaxHeat |      CritCost | Spills | HotSpills | HotCalls | RegPressure
bench_kernel   |   592 | 12000000 |   10488056580 |      3 |        15 |        0 | 0/12i 6/16f
main           |    58 |       50 |          1305 |      0 |         0 |        2 | 3/12i 1/16f
[PGO] 5/5 loop headers bound to measured counts
```

Heat is propagated outermost-first: a loop body is the max of its measured header count and
the heat it inherits, and every node inside the loop is raised to that value. Two older
behaviours made hot kernels look cold:

* propagation copied only the *header's* heat over `[header, back-edge]`, so a back edge
  that did not resolve left the whole body at the core-entry count (3-body reported
  `CritCost = 138,840` for a 200,000-iteration body; it is now `1.05e10`);
* loops with no measured counter dropped back to the core-entry count instead of inheriting
  the enclosing loop.

---

## 3. Per-Wire Netlist Annotations

Combining `--heatmap` and `--netlist` annotates every live wire with its `heat=<N>` and latency-weighted `cost=<N>`:

```bash
./cfabric --profile-use=/tmp/sudoku.cfprof --heatmap --netlist --emit-only examples/c/sudoku_dlx.c 2> /tmp/sudoku_heat.ir
```

```text
  w16843 LABEL         in=(-,-,-) reg=-     L314 heat=485760 cost=0
  w16846 MEM_LD        in=(16845,16844,-) reg=x21   heat=485760 cost=1943040
  w16848 MEM_LD        in=(16847,16846,-) reg=x24   heat=485760 cost=1943040
  w16850 AND           in=(16848,16849,-) reg=x9    heat=485760 cost=485760
```

### Wire Fanout (one node driving several nodes)

A wire *is* its producer's node index (`Node.in0/in1/in2` hold wire ids; there is no
destination field), so a single node output can drive any number of consumers. Nothing is
duplicated to satisfy a single-sink constraint: `OP_COPY` nodes are eliminated by
`--heatmap` time and measure **0** across the benchmark suite.

Measured on the 3-Body kernel (`bench_kernel`, 672 nodes, 493 consumed wires):

| Fanout | 1 | 2 | 3 | 4 | 7 | 8 | 9 |
|---|---|---|---|---|---|---|---|
| Wires | 358 | 80 | 37 | 9 | 3 | 1 | 5 |

That is **135 wires (27%) with fanout >= 2 and a maximum of 9**. Inside the 312-node hot
loop, 65 wires (21%) fan out, and **31 of those are `STACK_ADDR`**: one frame-base
computation feeding many `[sp, #off]` accesses. That sharing is what lets the ARM64
addressing fold delete the per-access `add`, so high fanout on address wires is the
normal, desirable case rather than a routing problem.

`CritCost` charges each node **once** (`heat * latency`); it does not multiply by fanout,
because a node executes once regardless of how many consumers read its result. Fanout
therefore never inflates the cost table - if you see a large `CritCost`, it comes from
heat or latency, not from connectivity.

---

## 4. Thermal Circuit Visualizations (SVG)

Both netlist visualization tools automatically detect `heat=<N>` annotations and switch to a 5-band thermal palette:

| Heat | Color | Meaning |
|---|---|---|
| `1` | Blue (`#3B82F6`) | Cold (executed once / setup) |
| `10` | Green (`#10B981`) | Warm (1-deep loop or few calls) |
| `100` | Amber (`#F59E0B`) | Moderate hot path |
| `1,000` | Orange (`#F97316`) | Hot inner loop |
| `10,000+` | Red (`#EF4444`) | Critical hotspot |

### Single-Core Circuit & Wire Heat Map (`tools/netlist_graph.py`)
Draws every node (`w0..wN`) and directed operand wire for a specific function, with node fill/border and wire stroke width/opacity scaled by heat:

```bash
python3 tools/netlist_graph.py \
  --dump /tmp/sudoku_heat.ir \
  --label sudoku_dlx.c \
  --core propagate_grid \
  --core-svg /tmp/propagate_grid_heat.svg \
  --poster /tmp/sudoku_poster_heat.svg
```

### Summary Dashboard (`tools/netlist_svg.py`)
Draws the opcode-kind mosaic (left border = peak heat per opcode), RTL role breakdown, and IP core bars colored by peak heat:

```bash
python3 tools/netlist_svg.py --dump /tmp/sudoku_heat.ir -o /tmp/sudoku_summary_heat.svg
```

---

## 5. How the Compiler Uses Heat Automatically

Even without passing `--heatmap`, `cf_compute_core_heat()` runs inside the optimization and PnR pipeline:

- **Heat-guided inlining (`src/opt.c`)**: Hot call sites (`heat >= 10` / `>= 100`) unlock higher leaf-callee size budgets and relaxed ARM64 register-pressure caps (since leaf callees' short, call-free locals color into caller-saved `x12..x15`), while cold call sites stay compact.
- **Heat-weighted Flip-Flop pinning (`src/pnr.c`)**: Each local variable slot's priority weight is the sum of `g_cf_node_heat[i]` across its reads and writes, ensuring the hottest loop-carried variables win pinned hardware registers before cooler locals spill.
- **Hot-loop Belady eviction (`src/pnr.c`)**: Inside hot loops (`heat >= 10`), when all combinational registers are occupied, linear scan evicts the active wire with the farthest next use instead of blindly spilling the newest wire.

---

## 6. Corpus-Wide Gap Analysis (`tools/gap_diff.py`)

While `--heatmap` shows where time goes *inside* CFabric, [`tools/gap_diff.py`](../tools/gap_diff.py) compares CFabric against **Clang `-O3`** across the entire benchmark corpus to surface **general, recurring compiler gaps** (rather than tuning one kernel in isolation).

### Usage

```bash
# Run all 17 benchmarks in bench/benchmark_vs_clang.py + Corpus-Wide Root-Cause Ranking
python3 tools/gap_diff.py --all --reps 3

# Inspect a single benchmark (by substring) or standalone C file
python3 tools/gap_diff.py "FFT" --reps 5
python3 tools/gap_diff.py "Fortran" --reps 5
python3 tools/gap_diff.py path/to/file.c

# Every adapted algorithm example in examples/c/allalgorithms/ (same scan, its own table and geomean)
python3 tools/gap_diff.py --examples --reps 3

# Export structured JSON baseline, and print the Topology, Branch Entropy,
# Register Pressure, and Parallelization Escape inspectors
python3 tools/gap_diff.py --all --topo --entropy --pressure --escape --json /tmp/gaps_base.json

# Run the full unified deep diagnostics (--topo --entropy --pressure --escape + tools/ suite)
# and optionally time eligible benchmarks under --parallel
python3 tools/gap_diff.py --all --deep --parallel-probe --json /tmp/gaps_deep.json

# After a compiler change, diff against the saved baseline to flag regressions / dirty areas
python3 tools/gap_diff.py --all --topo --baseline /tmp/gaps_base.json
```

### How It Works

1. **Wall-clock & Checksum Gate**: Runs both CFabric and `clang -O3` for `--reps` iterations, reporting median ms, `CF/O3` ratio, and asserting bit-identical checksums.
2. **PGO v2 Hotspot Discovery**: Runs `--profile-gen` / `--profile-use --heatmap` on the original source (keeping all `static` helpers intact so inlining matches the real build 1:1) to identify the top functions covering ≥90% of `CritCost`. `main` is normally skipped as setup code, but it counts as a hotspot when it holds ≥50% of the `CritCost` -- the case where the kernel is a small leaf that was inlined into it (`examples/c/allalgorithms/matmul.c`).
3. **ARM64 Instruction-Mix Diff**: Compiles both to `.o` (exposing only the non-inlined hotspot symbols) and classifies `objdump -d` per hotspot into structural delta tags:
   - `SIMD(cf=..., o3=...)` — Clang emitted NEON vector ops where CFabric stayed scalar.
   - `INLINE(cf_bl=..., o3_bl=...)` — CFabric kept `bl` calls that Clang inlined or fused (e.g. `sin`+`cos` → `___sincos_stret`).
   - `IFCONV(cf_sel=..., o3_sel=...)` — Clang emitted more branchless `csel`/`cset` and fewer conditional branches.
   - `SPILL(cf=..., o3=...)` — Excess `[sp, ...]` stack traffic in hot functions.
   - `MEM/LICM(cf=..., o3=...)` — Excess `ldr`/`str` traffic (>25% above Clang `-O3`).
   - `UNROLL` / `BLOAT` — Significant hot-function instruction-count divergence.
4. **Corpus-Wide Root-Cause Ranking**: Aggregates all benchmarks where `CF > 1.03× Clang -O3` by root-cause category and total excess `%` gap, giving an objective, data-backed priority list for the next general optimization pass.
5. **Topology Error Inspector (`--topo`)**: Reconstructs each ARM64 hotspot's CFG (basic blocks, branch edges, and back-edge natural loops) from `objdump -d` and validates 5 spatial rules against Clang `-O3`:
   - `SPILL_IN_LOOP` — `[sp, ...]` stack spills inside natural loops (`loop_depth >= 1`) vs. Clang `-O3`.
   - `CALL_IN_LOOP` — Un-inlined `bl`/`blr` calls inside loop bodies.
   - `REDUNDANT_EDGE` — Unconditional `b` to the immediately following block or branch-to-branch trampoline.
   - `UNREACHABLE_GAP` — Disconnected basic blocks (excluding indirect-branch jump tables).
   - `HOT_COLD_OVERLAP` — Cold `ret`/`bl` blocks laid out spatially inside a loop's address span.
6. **Consecutive-Scan Baseline Diff (`--baseline <prev.json>`)**: Compares the current scan against a previous `--json` baseline, reporting per-benchmark ratio delta, loop-spill delta (`prev->curr`), geomean change, and flagging `DIRTY / REGRESSED` areas (`> +2%` slowdown or new topology violations).
7. **Branch Entropy Inspector (`--entropy`)**: Parses the `[PGO] Branch Entropy Report` that `--profile-use --heatmap` prints (section 2) and, per hotspot, counts the branches by class (`HIGH (MUX)` / `MED` / `LOW (BR/OUTLINE)`) and lists the ones that are both hard to predict (`H ≥ 0.70`) and executed inside the hot loop (at least 10% of the core's peak heat). Each such branch is ranked by *exposure* = `(taken + not_taken) × H(p)`: executions scaled by unpredictability, a mispredict-exposure proxy from the heat model rather than a measured miss count. A hotspot with one gets the `BRENTROPY(exec=…,H=…)` root-cause tag, the dynamic counterpart of the static `IFCONV` tag, and every hotspot's entropy summary is written to the `--json` report.
8. **Register Pressure Inspector (`--pressure`)**: Compiles with `CF_PNR_CHECK=1` so Place & Route (`src/ir/pnr.c`) emits a portable `[pnr-pressure]` summary per core with exact peak simultaneous live Int/FP Flip-Flop slots (overall and inside loops), combinational wire peaks, call-crossing live counts, and spill/rematerialization totals. Hotspots are flagged with `INT_SAT`, `FP_SAT`, `COMB_SPILL` (combinational spills caused by slots starving the combinational window), or `CALL_CLOBBER` (live values crossing a call exceeding callee-saved registers).
9. **Parallelization & Escape-Hatch Inspector (`--escape`, `--parallel-probe`)**: Runs a `--parallel --emit-only` dry-run with `CF_PAR_DIAG=1` so `src/frontend/c/c_synth_par.inc` prints exact `[par]` `READY` / `REJECT: <reason>` lines (and any `cf_opt_validate_parallel()` diagnostic) for every counted `for` loop, paired with whole-unit SIMD counts and `CF_VEC_DIAG=1` (`[simd] MATCH/no match`) vectorizer diagnostics. Passing `--parallel-probe` additionally times eligible (`READY`) benchmarks under `--parallel` with checksum verification to report measured multi-core speedup.
10. **Unified Deep Diagnostics (`--deep`)**: Enables `--topo --entropy --pressure --escape` together and materializes the scanned benchmarks into a temporary directory to run `tools/cost_attribution.py`, `tools/simd_survey.py` (which classifies `NEON-128`, `SSE-128`, `AVX2-256`, and `AVX512-512` across `--arch arm64|x64`), `tools/simd_value.py`, `tools/frame_check.py`, and `tools/density_report.py` in one pass.

## 7. Static Timing (`--timing`)

Where `--heatmap` says *how much* a core costs, `--timing` says *how deep* its
dependency chain is. It runs two relaxations over the flat netlist between
sequential boundaries (Flip-Flop reads/writes, calls, ports):

```bash
./cfabric --timing --emit-only examples/c/sudoku_dlx.c
./cfabric --timing=0.7 --emit-only examples/c/sudoku_dlx.c   # 0.7 ns per latency unit
./cfabric --netlist --timing --emit-only tests/programs/03_dsp_fusion.c
```

| Column | Meaning |
|---|---|
| `Long` | Setup critical path: latest arrival, max over predecessors |
| `Short` | Hold proxy: earliest arrival seeded only at Flip-Flop reads; `0` is a direct flop-to-flop copy |
| `Fmax(MHz)` | `1 / (Long × ns_per_unit)`; `ns_per_unit` defaults to `1.0` and is set with `--timing=<ns>` |
| `Critical path` | The op chain ending at the `Long` wire (up to 8 ops) |
| `Attrib` | Latency on the critical path per op family (`fpdiv`, `div`, `call`, `mem`, `mul`, `alu`, `spill`), most expensive first; the values sum to `Long` |
| `Work` | Sum of every live node's latency in the core |
| `ILP` | `Work / Long`: an upper bound on exposed parallelism. `~1` is one dependency chain (latency-bound); high values mean the core is throughput-bound |
| `Hot` | With `--heatmap`: the deepest arrival among hot nodes (heat within two orders of the core's peak, and at least one loop deep). `Long` alone can chase cold code, so compare the two |

Latencies come from `cf_op_latency()` (the same weights as `CritCost`), with
Flip-Flop pins, constants, address materialization and control pins at `0`, and
`+8` for a spilled value (store + reload). `--netlist --timing` annotates every
wire with its `long=` / `short=` arrival, so a high-heat wire can be checked
against a deep path on the same line.

The model is deliberately relative: it ignores clock skew, real gate delays and
per-(launch, capture) hold pairs, so treat `Short = 0` as a warning to inspect,
not as signoff. See [`timing-analysis.md`](timing-analysis.md) for the corpus
audit, the heat × depth workflow, and worked case studies. Inter-core calls are charged their own latency but the callee's
internal path is reported separately in the callee's row.

The `Attrib` column answers *why* a path is deep: `fpdiv=28` points at
division/sqrt strength reduction, `spill=16` at register pressure, `mem=12` at
address/load chains and `call=6` at an un-inlined call on the path. It walks the
same predecessor chain `Long` was built from, so the family costs always sum to
`Long`. `Work` and `ILP` answer the complementary question: a core with
`ILP ≈ 1` has no independent work to overlap and is latency-bound, while a high
`ILP` means the critical path is short relative to the total work and the cost
is instruction count. `Hot` guards against optimizing cold code: in
`sudoku_dlx` the deepest `dlx_search` path (`Long=21`) is the magic-number
division in the solution-reporting block (`heat=10`), while the hot loop sits at
`heat=10000`, so `Hot` reports only the deepest path through nodes within two
orders of that peak. All three are netlist-level models, not measured IPC.

`tools/gap_diff.py` consumes the table and adds a
`CRITPATH(hot=…,top=<family>)` root-cause tag to hotspots whose *hot* critical
path (falling back to `Long` when heat is unavailable) is at least
`CRITPATH_MIN` latency units deep, alongside `SPILL`, `IFCONV` and
`BRENTROPY`; the full breakdown is also written to the `--json` report under
each hotspot's `timing` key.
