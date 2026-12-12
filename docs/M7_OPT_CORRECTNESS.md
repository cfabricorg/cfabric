# CFabric Milestone 7: Compiler Optimization and Correctness

## Architecture Mapping
CFabric's optimization and backend pipeline uses FPGA-inspired terminology that maps directly to standard compiler passes:

| Optimization / Backend Area | CFabric Component |
| :--- | :--- |
| **Constant folding** | `src/ir/opt.c` (`pass_const_and_sr`) |
| **Common subexpression elimination** | `src/ir/opt.c` (Per-BB LVN + Cross-BB Dominating Load-CSE) |
| **Dead-code elimination** | `src/ir/opt.c` (`pass_dce`) |
| **Loop-invariant code motion** | `src/ir/opt.c` (`pass_licm`, `hoist_globals`) |
| **Load/store forwarding** | `src/ir/opt.c` (`pass_sroa`, Pass 4b1, Store-to-Load Forwarding) |
| **Alias analysis** | `src/ir/opt.c` (Exact non-aliasing check, `cf_compute_global_addr_taken`) |
| **Function inlining** | `src/ir/opt.c` (`P_INLINE`) |
| **Tail-recursion elimination** | `src/ir/opt.c` (`pass_tail_accum_loop`) |
| **Register allocation** | `src/ir/pnr.c` (Dual-Bank Linear-Scan PnR: Flip-Flops & Comb) |
| **Spill handling** | `src/ir/pnr.c` (`g_cf_remat` rematerialization & stack spill slots) |
| **Instruction selection** | `src/ir/opt.c` (`pass_dsp_fusion`) + `src/arch/bitstream_*.c` |

## `-O0` / `CF_NO_OPT=1` Unoptimized Mode
`cf_opt_netlist()` now respects `-O0` (and `CF_NO_OPT=1`), skipping all optional optimization passes while still running mandatory validation (`cf_opt_validate_parallel`, `cf_opt_validate_unrolled`, `cf_ir_validate`) and static BSS layout (`cf_layout_static_bss`), followed by `pnr.c` register allocation. This enables direct A/B differential testing between `-O0` and `-O2`.

## Correctness Assumptions per Pass
1. **Constant Folding (`pass_const_and_sr`)**: Only pure operations with constant operands are folded. Division/modulo by zero is never folded; signed (`OP_SDIV`, `OP_ASHR`) vs. unsigned (`OP_UDIV`, `OP_LSHR`) semantics are preserved.
2. **CSE (Per-BB LVN & Load-CSE)**: Only pure, non-trapping operations are value-numbered. Load-CSE is restricted to dominated single-predecessor paths and is invalidated on any potentially aliasing store or call.
3. **Dead-Code Elimination (`pass_dce`)**: Side-effecting nodes (stores, calls, branches, returns, MMIO) are always treated as live roots; only unreachable/unused pure nodes are marked `FLAG_DEAD`.
4. **LICM (`pass_licm`, `hoist_globals`)**: Only pure, non-trapping loop-invariant expressions and `OP_GLOB_ADDR` are hoisted.
5. **Load/Store Forwarding (`pass_sroa`, Pass 4b1)**: `OP_ALLOCA`s with taken addresses are excluded from SROA. Store-to-load forwarding invalidates cached values on any potentially aliasing store or call.
6. **Alias Analysis**: Distinct `OP_ALLOCA`s, non-address-taken globals, and non-overlapping constant offsets are proven disjoint; unknown pointer pairs conservatively may-alias.
7. **Function Inlining (`P_INLINE`)**: Recursive cycles and indirect/address-taken targets are excluded or guarded; parameter/return wiring preserves call-by-value semantics.
8. **Tail-Recursion Elimination (`pass_tail_accum_loop`)**: Only associative self-recursive accumulator patterns with no post-call side effects are converted to loops.
9. **Register Allocation (`src/ir/pnr.c`)**: Exact CFG backwards dataflow liveness ensures values live across calls are placed in callee-saved Flip-Flops or spilled/rematerialized, never left in clobbered Comb registers.
10. **Spill Handling (`g_cf_remat`, `src/ir/pnr.c`)**: Only pure, invariant expressions (e.g., constants, `OP_GLOB_ADDR`) are rematerialized; other spills use dedicated stack slots.
11. **Instruction Selection (`pass_dsp_fusion`, `bitstream_*.c`)**: Fused `MADD`/`MSUB`/`ADD_SHL`/`FMADD`/`FMSUB` and target encodings preserve exact integer wraparound and IEEE-754 semantics.

## Verification
- `tests/core/test_opt_correctness.py`: A/B (`-O0` vs `-O2`) regression suite covering all 11 areas + performance timing comparison.
- `tests/core/test_ir_invariants.py` & `tests/core/test_correctness_fixes.py`: IR invariant and correctness regression suites.
