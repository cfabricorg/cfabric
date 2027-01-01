# `chapel` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/chapel/` (24 files, ~7,616 LOC)
- **Tests:** `tests/frontends/chapel/`
- **Overall verdict:** **BLACK** (strong `--safe` module/GPU-cache subsystem, but **9 BLACK** and **4 RED** bugs in core scalar/array/string semantics, **2 ORANGE**, **1 GREEN**)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **BLACK** | Trailing `\` at EOF in `"..."` steps past `\0` (OOB read UB) (`CHPL-01`). |
| Parsing / AST | **BLACK** | Empty `select ... otherwise {}` dereferences `NULL` (SIGSEGV) (`CHPL-04`); tuple decl/assign drops excess RHS (`CHPL-10`). |
| Scoping / Names | **ORANGE** | Clean `--safe` module loader (`CHPL-16`); `use Sort/Random/Time/Memory/String/IO` are silent no-ops (`CHPL-15`). |
| Types / Checking | **BLACK** | `STRING` (=8) > `F64` breaks `< I32` checks -> OOB write `p->max_used[8]` (`CHPL-02`). |
| Control Flow | **BLACK** | Strided/counted `lo..<hi` ignores `inclusive` (`CHPL-05`); `break`/`continue` leak loop-local heap arrays (`CHPL-11`). |
| Functions / Closures | **ORANGE** | Generics, `param`/`type`, `where` overloads, iterators work; no closures/`out`/`inout`/scalar `ref`-to-`ref` forwarding. |
| Aggregates / Memory | **BLACK** | Mutable bounds bypass bounds check (`CHPL-06`) and `CHECK_SHAPE` (`CHPL-07`); 2D slice `writeln` ignores strides (`CHPL-08`); `ch_strat` 64-slot ring clobbers strings (`CHPL-09`). |
| Errors / Diagnostics | **ORANGE** | Clean `ch_error` file/line/col diagnostics; raw `getenv("CF_CHAPEL_DUMP_C")` bypasses `--safe` (`CHPL-15`). |
| Runtime / IR Lowering | **BLACK** | Constant `max`/`min reduce [...]` silently prints `0` (`CHPL-03`); nested `REDUCE` fails (`CHPL-13`); `params.c` shift/`**` UB (`CHPL-12`). |
| Test Coverage | **ORANGE** | 112 tests across 6 files; missing negative/edge tests for BLACK/RED items. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| CHPL-01 | **BLACK** | source | [lexer.c:109](../../../src/frontend/chapel/lexer.c#L109) | `ch_scan` | Trailing `\` at EOF in string steps past `\0` (OOB read UB). | Check NUL/newline after stepping past `\`. |
| CHPL-02 | **BLACK** | source | [parser.c:824](../../../src/frontend/chapel/parser.c#L824) | `primary` | `STRING` (=8) passes `< I32` check -> OOB write `p->max_used[8]` and leaks `STRING` into reductions. | Use `is_numeric(t)` (`t >= I32 && t <= F64`) everywhere. |
| CHPL-03 | **BLACK** | verified | [parser.c:736](../../../src/frontend/chapel/parser.c#L736) | `primary` | Constant `max`/`min reduce [1, 5, 3]` ignored by `params.c:evaluate()` -> silently prints `0`. | Handle `"max"`/`"min"` in `params.c:evaluate()`. |
| CHPL-04 | **BLACK** | source | [parser.c:1860](../../../src/frontend/chapel/parser.c#L1860) | `parse_statement` | Empty `select ... otherwise {}` dereferences `NULL` (SIGSEGV). | Guard `while (*link)` and reject duplicate `otherwise`. |
| CHPL-05 | **BLACK** | verified | [lower.c:831](../../../src/frontend/chapel/lower.c#L831) | `range_loop` | Strided/counted `lo..<hi by s` / `# c` ignores `inclusive`, running `lo..hi` (`0 2 4`). | Adjust `hi` when `!s->inclusive` using unsigned span math. |
| CHPL-06 | **BLACK** | source | [lower.c:86](../../../src/frontend/chapel/lower.c#L86) | `same_bound` | Elides bounds checks on mutable domain bounds -> heap buffer overflow when `n` grows. | Require `a->symbol->immutable` in `same_bound()`. |
| CHPL-07 | **BLACK** | source | [slices.inc:17](../../../src/frontend/chapel/slices.inc#L17) | `domain_relation` | Skips `CHECK_SHAPE` when mutable `n` changes between two array declarations -> heap overflow. | Return `relation = 2` (runtime check) for mutable bounds. |
| CHPL-08 | **BLACK** | verified | [lower.c:1112](../../../src/frontend/chapel/lower.c#L1112) | `lower_statements` | `writeln(arr2d)` hardcodes `r * n_1 + c`, ignoring strides (`13 20` instead of `21 22`). | Use `stride(p, arr, 0)` and `stride(p, arr, 1)`. |
| CHPL-09 | **BLACK** | verified | [lower.c:1850](../../../src/frontend/chapel/lower.c#L1850) | `ch_lower` | `ch_strat` 64-slot global static ring overwrites live indexed chars (`"a"` -> `"b"`). | Use a `static const char table[256][2]` lookup table. |
| CHPL-10 | **RED** | source | [parser.c:1647](../../../src/frontend/chapel/parser.c#L1647) | `location_decl` | Tuple destructuring/assignment silently drops excess RHS elements. | Check `if (k != count || e)`. |
| CHPL-11 | **RED** | source | [lower.c:1210](../../../src/frontend/chapel/lower.c#L1210) | `lower_statements` | `break`/`continue` skip `free()` of loop-local heap arrays. | Emit `free(v%d)` for live loop-local arrays before jumping. |
| CHPL-12 | **RED** | source | [params.c:89](../../../src/frontend/chapel/params.c#L89) | `evaluate` | Unguarded host C UB on `param` `<<`/`>>` and signed `**`. | Validate shift bounds and use `__builtin_mul_overflow`. |
| CHPL-13 | **RED** | source | [lower.c:620](../../../src/frontend/chapel/lower.c#L620) | `expr` | Nested `REDUCE` in any subexpression fails lowering. | Hoist all `REDUCE` subexpressions into temps before stmt. |
| CHPL-14 | **ORANGE** | source | [lower.c:1187](../../../src/frontend/chapel/lower.c#L1187) | `lower_statements` | `readln(string)` uses `scanf("%1023s")` (word, not line); dynamic strings leak. | Use `fgets`/`getline` and scope-owned string cleanup. |
| CHPL-15 | **ORANGE** | source | [lower.c:1990](../../../src/frontend/chapel/lower.c#L1990) | `chapel_compile_pipeline` | Raw `getenv("CF_CHAPEL_DUMP_C")` bypasses `--safe`; `use Sort/Random/etc` silent no-ops. | Use `cf_safe_getenv` and reject unimplemented std modules. |
| CHPL-16 | **GREEN** | source | [modules.c:9](../../../src/frontend/chapel/modules.c#L9) | `ch_module_source` | Safe-mode aware module loader and SHA-256 verified GPU cache (`cache.c`). | Already GREEN. |

## GREY / Open Design Decisions

- String memory ownership model (scope-owned cleanup vs arena/RC).
- Dedicated `MAX_RANK = 2` numeric/GPU kernel subset vs general-purpose Chapel.
- AST-level Metal/HIP emitters vs shared IR projection lowering.
