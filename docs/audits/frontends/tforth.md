# `tforth` (Typed Forth) Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/tforth/` (`borrow.h/c`, `direct.h/c`, `forth.c`, ~4,279 LOC), `ROADMAP.md`
- **Tests:** `tests/frontends/tforth/test_tforth.py`
- **Overall verdict:** **ORANGE** (disciplined stack-effect & linear-ownership design with **1 BLACK** borrow-checker CFG bug, **2 RED** bugs, **9 ORANGE** debts, **3 GREEN**)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **GREEN** | Clean token/comment/string/radix scanner and `realpath`-checked `include`/`require` (`TFORTH-14`). |
| Parsing / AST | **ORANGE** | Single-pass stack-effect compiler; unreachable code skips validation and misparses `TO` (`TFORTH-03`). |
| Scoping / Names | **ORANGE** | Word names tied directly to lowercase C identifiers with manual denylist (`TFORTH-11`). |
| Types / Checking | **BLACK** | Strong static stack/linear-ownership checker, downgraded by missing `cf_tf_loans_branch` in `flow_branch` (`TFORTH-01`). |
| Control Flow | **RED** | `FORTH_BASE_CELL` causes `vsnprintf("%s", NULL)` UB at joins (`TFORTH-02`); `flow_branch` drops loan CFG edges (`TFORTH-01`). |
| Functions / Closures | **ORANGE** | Forward calls, recursion, owned/borrowed returns, threads/tasks; single return value only (`TFORTH-12`). |
| Aggregates / Memory | **GREEN** | Rigorous C-ABI entry guards (null, align, bounds, wraparound, UTF-8, pairwise disjointness) (`TFORTH-13`). |
| Errors / Diagnostics | **GREEN** | File+line diagnostics preserved across nested includes and native overflow traps. |
| Runtime / IR Lowering | **ORANGE** | Direct IR path is clean (`TFORTH-08`); file I/O bakes host POSIX constants (`TFORTH-06`); RV32 unary overflow gap (`TFORTH-07`). |
| Test Coverage | **GREEN** | 1,633-line suite with Gforth differential tests, direct/C parity, and C-ABI guard tests. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| TFORTH-01 | **BLACK** | verified | [forth.c:2674](../../../src/frontend/tforth/forth.c#L2674) | `flow_branch` | Omits `cf_tf_loans_branch(label, token.line)`, disconnecting `else` and loop-exit blocks in loan CFG so `slice!` bypasses live shared borrows (returns `42` in both C and `--tforth-direct`). | Call `cf_tf_loans_branch(label, token.line);` in `flow_branch()`. |
| TFORTH-02 | **RED** | verified | [forth.c:938](../../../src/frontend/tforth/forth.c#L938) | `declare_value` | `FORTH_BASE_CELL` returns `NULL` from `value_ctype()` and lacks early return in `declare_value()` -> `vsnprintf("%s", NULL)` UB / `(null) __tf_vN;`. | Early-return for `FORTH_BASE_CELL` or reject at joins cleanly. |
| TFORTH-03 | **RED** | verified | [forth.c:3106](../../../src/frontend/tforth/forth.c#L3106) | `emit_sequence` | Unreachable code skips all validation (`exit totally_nonexistent_word + /` compiles) and fails to skip `to`/`task-start` operands (`exit to then`). | Consume operands for all prefix-parsing words and validate unreachable code. |
| TFORTH-04 | **ORANGE** | source | [borrow.c:49](../../../src/frontend/tforth/borrow.c#L49) | `cf_tf_loans_label` | No bounds check on `label < MAX_NODES` (can overflow in large `task-word`). | Guard `label >= MAX_NODES` with `cf_die`. |
| TFORTH-05 | **ORANGE** | source | [forth.c:1013](../../../src/frontend/tforth/forth.c#L1013) | `check_stack_loans` | NLL last-use checking only covers `slice!` on `owned-slice`. | Extend NLL liveness to moves/drops/reborrows and byte/string views. |
| TFORTH-06 | **ORANGE** | source | [forth.c:3287](../../../src/frontend/tforth/forth.c#L3287) | `emit_io_helpers` | Bakes host `F_OK`/`O_WRONLY` into target C; casts `long long` seek to `long`. | Target-OS-aware runtime shim + 64-bit seek. |
| TFORTH-07 | **ORANGE** | source | [forth.c:1346](../../../src/frontend/tforth/forth.c#L1346) | `emit_integer_unary` | RV32 omits two-limb overflow guards on `1+`/`1-`/`negate`/`abs`/`/mod`. | Centralize RV32 64-bit checked arithmetic. |
| TFORTH-08 | **ORANGE** | source | [forth.c:3430](../../../src/frontend/tforth/forth.c#L3430) | `emit_direct_words` | `--tforth-direct` covers a narrow subset (fails cleanly). | Add disjointness guards and expand direct lowering. |
| TFORTH-09 | **ORANGE** | source | [direct.c:404](../../../src/frontend/tforth/direct.c#L404) | `countdown_bounds` | BCE only matches one exact two-block countdown shape. | Dominating range/IV fact pass over `TfBlock` CFG. |
| TFORTH-10 | **ORANGE** | source | [forth.c:2592](../../../src/frontend/tforth/forth.c#L2592) | `joins_owners` | Owner joins limited to `owned-slice` at `IF`/`BEGIN` (not `DO`/`CASE` or other owners). | Generalize across owner kinds and `DO`/`CASE`. |
| TFORTH-11 | **ORANGE** | source | [forth.c:508](../../../src/frontend/tforth/forth.c#L508) | `check_identifier` | Word names tied to lowercase C idents with manual denylist. | Deterministic Forth-to-C symbol mangling. |
| TFORTH-12 | **ORANGE** | source | [forth.c:719](../../../src/frontend/tforth/forth.c#L719) | `read_words` | Single return value only; no generics/`EXECUTE`; fixed caps. | Multi-value internal ABI + typed execution tokens. |
| TFORTH-13 | **GREEN** | source | [forth.c:3128](../../../src/frontend/tforth/forth.c#L3128) | `emit_parameter_guards` | Rigorous C-ABI entry guards (null, align, bounds, wraparound, UTF-8, disjointness). | Already GREEN. |
| TFORTH-14 | **GREEN** | source | [forth.c:656](../../../src/frontend/tforth/forth.c#L656) | `load_included` | Safe `realpath` include/require with cycle & `--tforth-unsafe` checks. | Already GREEN. |
| TFORTH-15 | **GREEN** | source | [borrow.c:123](../../../src/frontend/tforth/borrow.c#L123) | `scan` | Sound backward fixed-point liveness solver with parallel copies. | Already GREEN (needs `TFORTH-01` CFG edge fix). |

## GREY / Open Design Decisions

- Forth name mangling vs lowercase C-identifier ABI.
- Convergence of generated-C vs `--tforth-direct` lowering.
