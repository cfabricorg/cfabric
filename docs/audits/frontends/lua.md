# `lua` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/lua/` (7 files, ~1,511 LOC including README)
- **Tests:** `tests/frontends/lua/test_lua.py`, `tests/frontends/lua/test_native.py`
- **Overall verdict:** **ORANGE** (cleanest monomorphic core in Wave 1; **0 BLACK**, **1 RED** bug, **9 ORANGE** debts, **4 GREEN**, **1 GREY**)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **ORANGE** | Clean lexer; debt: locale-dependent `strtod`, `1..2` fails as malformed number, EOF line on unterminated long bracket. |
| Parsing / AST | **ORANGE** | Solid direct-to-IR Pratt parser; uncalled function bodies skipped by keyword counter (`LUA-03`). |
| Scoping / Names | **ORANGE** | Accurate lexical scoping/shadowing/`repeat...until`; captures compare raw source pointers (`LUA-04`). |
| Types / Checking | **GREEN** | Strict static monomorphic types; mismatches fail closed with clear diagnostics. |
| Control Flow | **RED** | Solid overall, but numeric `for i = 1, 5, 0` uses `CC_GT` instead of `CC_GE`, skipping the loop (`LUA-07`). |
| Functions / Closures | **ORANGE** | Clean specialization cache (`LUA-02`) and chunk captures; no nested decls, mutual recursion, varargs, or escaping closures. |
| Aggregates / Memory | **ORANGE** | Dense stack `f64` arrays with bounds checks; latent `FLAG_PURE` on mutable table loads (`LUA-08`) and unsigned underflow check (`LUA-09`). |
| Errors / Diagnostics | **GREEN** | Clear `cf_micro_diag_error_at` line/col diagnostics across lexing, typing, and limits. |
| Runtime / IR Lowering | **GREEN** | Exact LuaJIT BitOp rounding (`LUA-10`), sound stack memoization (`LUA-11`), conservative NEON widening (`LUA-12`). |
| Test Coverage | **ORANGE** | Strong core + optional LuaJIT oracle; missing tests for `step == 0`, `1..2`, `table+memo > 32KiB`, aliasing under opt. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| LUA-01 | **ORANGE** | source | [lexer.inc:115](../../../src/frontend/lua/lexer.inc#L115) | `lex` | Locale-dependent `strtod`, rejects `1..2`, lacks `\\\n`/`\z`, reports EOF line on unterminated long bracket. | Stop number scan before `..`; save start line/col in `scan_bracket`. |
| LUA-02 | **GREEN** | source | [lua.c:93](../../../src/frontend/lua/lua.c#L93) | `invoke` | Clean monomorphic specialization cache with fail-closed limits. | Already GREEN. |
| LUA-03 | **ORANGE** | source | [stmt.inc:3](../../../src/frontend/lua/stmt.inc#L3) | `declaration` | Uncalled function bodies skipped by keyword depth counter without full syntax check. | Parse/validate body syntax even when uncalled. |
| LUA-04 | **ORANGE** | source | [ir.inc:100](../../../src/frontend/lua/ir.inc#L100) | `lookup` | Capture resolution compares raw source-buffer pointers (`l->name.ptr >= def->name.ptr`). | Store explicit declaration sequence index. |
| LUA-05 | **ORANGE** | source | [expr.inc:10](../../../src/frontend/lua/expr.inc#L10) | `literal` | `..` concat is literal-only, 4 KiB buffer, unguarded `strchr` on raw NUL after `\`. | Guard NUL before `strchr`; support runtime concat or document clearly. |
| LUA-06 | **ORANGE** | source | [expr.inc:179](../../../src/frontend/lua/expr.inc#L179) | `application` | Hard-matched builtins; `io.write` statement-only; no varargs/multiple returns. | Keep fail-closed; allow `io.write` in expr context if desired. |
| LUA-07 | **RED** | verified | [stmt.inc:249](../../../src/frontend/lua/stmt.inc#L249) | `loop` | Explicit `step == 0` uses `CC_GT` instead of `CC_GE`, skipping the loop instead of entering. | Use `CC_GE` to match Lua 5.1/LuaJIT (or reject `step == 0`). |
| LUA-08 | **ORANGE** | source | [expr.inc:339](../../../src/frontend/lua/expr.inc#L339) | `primary` | `FLAG_PURE` on mutable table `OP_MEM_LD` (and `OP_VLOAD` at `vector.inc:66`) is a latent aliasing hazard. | Remove `FLAG_PURE` from mutable table loads. |
| LUA-09 | **ORANGE** | source | [expr.inc:253](../../../src/frontend/lua/expr.inc#L253) | `table` | `32768 - p->core->local_mem_bytes` underflows unsigned if `local_mem_bytes > 32768`. | Guard `local_mem_bytes >= 32768` before subtraction. |
| LUA-10 | **GREEN** | source | [expr.inc:69](../../../src/frontend/lua/expr.inc#L69) | `bit_input` | Exact LuaJIT BitOp round-to-nearest-even semantics. | Already GREEN. |
| LUA-11 | **GREEN** | source | [memo.inc:6](../../../src/frontend/lua/memo.inc#L6) | `memo_candidate` | Sound 576B stack memoization with slot-0 sink excluding `0/-0/NaN/non-int/>63`. | Already GREEN. |
| LUA-12 | **GREEN** | source | [vector.inc:14](../../../src/frontend/lua/vector.inc#L14) | `vector_table` | Conservative ARM64 NEON widening (remove `FLAG_PURE` on `OP_VLOAD` per LUA-08). | Remove `FLAG_PURE` on `OP_VLOAD`. |
| LUA-13 | **ORANGE** | source | [expr.inc:260](../../../src/frontend/lua/expr.inc#L260) | `index_wire` | Dense arrays only; dynamic OOB calls `abort()`. | Offer recoverable trap for embedded JIT hosts if needed. |
| LUA-14 | **ORANGE** | source | [stmt.inc:157](../../../src/frontend/lua/stmt.inc#L157) | `unmodified` | Raw pointer array without dedup; overflow disables IV reuse unit-wide. | Track per-`Local` `modified` flag. |
| LUA-15 | **GREY** | source | [lua.c:1](../../../src/frontend/lua/lua.c#L1) | file header | Deliberate monomorphic subset without tagged values or runtime dispatch. | Confirm subset boundaries. |

## Verified Repro Snippet (RED)

- **LUA-07:** `./cfabric --lang=lua -e 'for i = 1, 5, 0 do print(i) break end print("done")'` → prints only `done` (LuaJIT prints `1` then `done`).

## GREY / Open Design Decisions

- Whether dynamic types, runtime string concatenation, escaping closures, multiple returns, varargs, and dict tables are permanent non-goals (`LUA-15`).
- Whether `for i = 1, 5, 0` should enter (`CC_GE`) or fail closed as invalid.
