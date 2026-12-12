# Static Timing Analysis: Finding Structural Gaps

`--timing` answers a different question from `--heatmap`: heat says *how much*
a core costs, timing says *how deep* its dependency chain is. This page covers
how to read the numbers, how they were used to audit the corpus, and what the
audit found.

> **Snapshot.** Numbers below were taken on 2026-12-07 on ARM64 macOS. The
> corpus and the allocator change; regenerate them with the commands in
> [§8](#8-reproducing).

The column reference lives in
[`heatmap-profiling.md` §7](heatmap-profiling.md#7-static-timing---timing);
this page is the *analysis* built on top of it.

---

## 1. Reading the table

```text
IP Core | Nodes | Long | Short | Fmax(MHz) | Critical path | Attrib | Work | ILP | Hot
shade   |   606 |   48 |     0 |      20.8 | ... FSQRT -> FDIV | fpdiv=28 mul=12 spill=8 | 927 | 19.31 | 48
```

- **`Long`** is the setup critical path: the latest arrival at any wire.
- **`Short`** is the hold proxy: the earliest arrival seeded only at Flip-Flop
  reads. `0` means a direct flop-to-flop copy.
- **`Attrib`** charges every unit on the `Long` path to an op family, so the
  values sum to `Long`.
- **`Work` / `ILP`** are total latency and `Work / Long`: `ILP ≈ 1` is one
  chain (latency-bound), high values mean the path is short relative to the
  work (throughput-bound).
- **`Hot`** (with `--heatmap`) is the deepest arrival among nodes within two
  orders of the core's peak heat.

The important habit: **`Long` alone is not a priority list**. In
`sudoku_dlx`'s `dlx_search`, `Long=21` is the magic-number division in the
solution-reporting block at `heat=10`, while the search loop runs at
`heat=10000`. `Hot` reports 13 for that core, and the `CRITPATH` tag in
`tools/gap_diff.py` gates on it.

---

## 2. Workflow: the heat × depth matrix

| | low `Long` | high `Long` |
|---|---|---|
| **high heat** | instruction-count / throughput problem: `UNROLL`, `IFCONV`, `SPILL` | true latency bottleneck: read `Attrib`, then `--netlist --timing` |
| **low heat** | ignore | cold code (solution/error paths, one-shot setup): ignore |

Use `--heatmap --timing` together, then `--netlist --timing` to walk the
critical path node by node (`long=` on each wire) and see where the units
accumulate. `tools/gap_diff.py` automates the same judgement across the
benchmark corpus and emits `CRITPATH(hot=…,top=<family>)`.

---

## 3. Corpus snapshot

145 cores from the 51-file C corpus (`examples/c/*.c`, `tests/programs/*.c`;
one file produced no cores). 60 have `Hot >= 8`. Family totals over the 56 cores where the deep path *is* the hot
path (`Hot == Long`, so `Attrib` describes what actually runs):

```text
mem=308  mul=177  alu=163  spill=72  fpdiv=42  div=40  call=6
```

The `mem` bulk is dominated by genuine dependent lookups and SIMD traffic, not
by redundant address arithmetic.

Top hot cores:

| Hot | ILP | Program : core | Attrib |
|---:|---:|---|---|
| 58 | 5.09 | `raytracer` : `main` | `fpdiv=42 mul=15 alu=1` |
| 43 | 37.70 | `39_simd_shifted_max` : `main` | `spill=24 mul=15 mem=4` |
| 24 | 4.25 | `41_simd_masked_blit` : `hsum` | `alu=12 mul=12` |
| 22 | 7.64 | `27_mux_cmp_imm_alias` : `main` | `alu=10 spill=8 mem=4` |
| 20 | 23.55 | `38_fortran_selfhost` : `vm_exec` | `div=10 mem=8 alu=2` |
| 19 | 36.74 | `corewar` : `main` | `div=10 mem=8 alu=1` |
| 17 | 30.82 | `sudoku_dlx` : `solve_dlx` | `spill=8 mem=4 mul=3` |

Two readings:

- Most hot cores have **high ILP**: they are not latency-bound, so breaking
  dependencies would not help. Their cost is volume (`mem`, `mul`) or pressure
  (`spill`).
- The exceptions with low ILP (`raytracer main` 5.09, `hsum` 4.25) are the ones
  where the depth itself matters.

---

## 4. Case studies

### `sudoku_dlx: dlx_search` — deep but cold

The longest path (`Long=21`) is `MEM_LD -> SMULH -> ... -> DSP_MSUB -> SMULH
-> ... -> MEM_ST`, the magic-number sequence for `rc / 81`, `rc % 81`,
`rem / 9`, `rem % 9` in the solution-recording block. Every node on it has
`heat=10`, while the core peaks at `heat=10000`. Optimizing it would be wasted
work, which is exactly what `Hot=13` is there to tell you.

### `sudoku_dlx: solve_dlx` — hot spill

`Long=17`, `Hot=17`, `Attrib` `spill=8`. The path ends
`DSP_MADD -> ADD(reg=SPILL) -> MEM_ST`; the `ADD` is a single-use value kept
alive across ~20 independent stores, so linear scan spills it and it
round-trips through a frame slot.

### `sudoku_dlx: propagate_grid` — pointer chase

`Long=10`, all hot: `ADD_IMM -> MEM_LD(PEERS[...]) -> MEM_LD(grid[cell]) ->
AND`. The two loads are a lookup-table indirection from the hidden-singles
loop. The address arithmetic is already one `ADD_IMM`; there is nothing to
hoist without changing the algorithm.

### `raytracer: shade` / `main` — FP divide chain

`shade` is `Long=48` (`fpdiv=28 mul=12 spill=8`), `main` is `Long=58`
(`fpdiv=42`). These are the only large FP paths and they are medium-heat, so
strength reduction of divide/sqrt is the follow-up if FP becomes the focus.

---

## 5. Rematerialization investigation

A spilled value that can be recomputed at its use is cheaper than a frame
round-trip. Two experiments:

1. **Integer constants (shipped).** A constant has no liveness, so it is
   always safe to re-emit as a `mov` immediate. `pnr_mark_remat` marks spilled
   integer `CONST`s and `load_int_op` materializes them. Effect: 12 constant
   spills removed across the corpus; code size drops on 3 of 51 programs
   (`sudoku_dlx` 16404 -> 16340 B, `18_unsigned_branch_immediates` 920 -> 912
   B, `13_c99_unions_goto_fnptr_macros` 1380 -> 1376 B). Runtime gain is below
   noise (4.29 vs 4.27 ms median on `sudoku_dlx`).
2. **`MEM_LD` with an `FFLOP_RD` base (rejected).** 16 such spills exist, but
   the pointer slot is dead before the load's last use in every case inspected
   (`27_mux_cmp_imm_alias`: slot 5's last event at w427, loads consumed at
   w437-445). The register may still hold the pointer, but that is not
   guaranteed, so the change was reverted rather than rely on it.

Most remaining spills are not rematerializable at all: `ADD` with operands
that die early, `CMP_IMM` / `OR` comparison chains, and FP chains.

---

## 6. Where the remaining cost is

The allocator spills the node it is currently allocating when no register is
free; it never evicts a cheaper live value or splits a live range. That is the
only mechanism left that would remove the hot spills (`solve_dlx`'s `ADD`, the
FP clusters in `shade`, the 24-unit path in `39_simd_shifted_max`).

Expected payoff, from the numbers above: large on the worst paths (a 43-unit
path that is 24 spill units), small on the benchmark geomean (real kernels have
1-9 spills per hot core and are also limited by pointer chases and FP divides).
It is high-risk work (liveness mistakes are silent miscompiles) and belongs on
its own branch with differential testing.

---

## 7. Limitations

- Latency units are abstract weights (`cf_op_latency`), not nanoseconds or
  cycles; `Fmax` is only a relative scale.
- No clock skew, no per-(launch, capture) hold pairs, so `Short` is a proxy.
- The netlist is pre-codegen: it ignores IPC, out-of-order overlap, branch
  mispredicts and the cache hierarchy.
- Static heat is `10^loop_depth` unless PGO is used, so `Hot` is a loop-depth
  proxy, not an execution count.

---

## 8. Reproducing

```bash
# Per-core table, with and without heat
./cfabric --timing --emit-only examples/c/sudoku_dlx.c
./cfabric --timing --heatmap --emit-only examples/c/sudoku_dlx.c

# Per-wire long=/short= arrival times
./cfabric --netlist --timing --heatmap --emit-only examples/c/sudoku_dlx.c

# Corpus-wide gap tags (adds CRITPATH(hot=…,top=…) to hotspots)
python3 tools/gap_diff.py --all --reps 3

# Code-size A/B of rematerialization
CF_NO_REMAT=1 ./cfabric --stats --emit-only examples/c/sudoku_dlx.c
./cfabric --stats --emit-only examples/c/sudoku_dlx.c

# Timing regression suite
python3 tests/core/test_timing.py
```
