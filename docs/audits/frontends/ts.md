# `ts` (TypeScript) Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/ts/` (52 files, ~15,527 LOC)
- **Tests:** `tests/frontends/ts/` (115 tests, 5,928 LOC)
- **Overall verdict:** **RED** (impressive native TS/JS runtime, JSON, and dense-array support, but **5 BLACK** silent-miscompile/UB findings from speculative optimizations, **8 RED** core JS/TS semantic gaps, **3 ORANGE**, **1 GREEN**, **1 GREY**)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **ORANGE** | Solid regexp/template/BigInt lexing; `console` hardcoded as keyword (`TS-14`), no string `\` continuations. |
| Parsing / AST | **RED** | Lacks labeled statements, top-level `do..while`, nested/rest/top-level destructuring (`TS-12`, `TS-13`). |
| Scoping / Names | **RED** | `for (let i = ...)` shares one cell (`TS-06`); `.ts` local function hoisting skipped (`TS-07`); `promotable()` `s[-1]` UB (`TS-05`). |
| Types / Checking | **BLACK** | `TS_TYPE_INT` leaks into `Number.isInteger`/`isFinite` -> silent `false` (`TS-01`); unary `+`/`-` rejects strings/bools (`TS-08`). |
| Control Flow | **RED** | No labeled `break`/`continue` (`TS-12`); `finally` non-local exit leaks `try` locals/return/error (`TS-10`). |
| Functions / Closures | **RED** | `async`/`await` runs synchronously with no microtask queue (`TS-09`). |
| Aggregates / Memory | **ORANGE** | Refcounted `CfTsAny`, inline shapes, dense arrays, SWAR JSON (`TS-18`) are strong; `finally` leaks (`TS-10`). |
| Errors / Diagnostics | **ORANGE** | Clear diagnostics; `ts_die` triggers double-compile during `ts_inferring` (`TS-15`). |
| Runtime / IR Lowering | **BLACK** | Speculative `TS_TYPE_INT` lacks overflow deopt (`TS-03`); Mandelbrot SIMD unguarded `OP_FTOI` (`TS-02`); `f64x2` sum reassociates IEEE-754 (`TS-04`); `1 ** Infinity` returns `1` (`TS-11`). |
| Test Coverage | **GREEN** | 115 tests covering CLI, BigInt, JSON, classes, generators, async, Node shims, SIMD, `--parallel`. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| TS-01 | **BLACK** | verified | [calls.inc:917](../../../src/frontend/ts/calls.inc#L917) | `number_member` | `Number.isInteger(i)`/`isFinite(i)` silently return `false` for versioned `TS_TYPE_INT` loop counters (`0` instead of `5`). | Handle `TS_TYPE_INT` explicitly or coerce to `TY_F64`. |
| TS-02 | **BLACK** | source | [statements.inc:1380](../../../src/frontend/ts/statements.inc#L1380) | `try_emit_ts_simd_mandelbrot` | Blindly casts `TY_F64` `width`/`maxIter` with `OP_FTOI` without integrality/finiteness guards. | Guard `OP_FTOI` with round-trip check or replace with IR pass. |
| TS-03 | **BLACK** | source | [statements.inc:1576](../../../src/frontend/ts/statements.inc#L1576) | `lower_loop` | Speculative `TS_TYPE_INT` loop versioning lacks overflow/precision deopt (`< 1e20` wraps `INT64_MAX`). | Prove safe-int bound or emit overflow deopt to `slow_loop`. |
| TS-04 | **BLACK** | verified | [statements.inc:810](../../../src/frontend/ts/statements.inc#L810) | `try_emit_ts_simd_array_sum` | 4x `f64x2` SIMD reduction reassociates IEEE-754 addition without fast-math flag. | Gate FP reassociation behind explicit fast-math flag. |
| TS-05 | **BLACK** | source | [declarations.inc:760](../../../src/frontend/ts/declarations.inc#L760) | `promotable` | `s[-1]` reads 1 byte before source buffer at byte 0 (underflow UB). | Guard `s == item->lex.token.text.ptr` before `s[-1]`. |
| TS-06 | **RED** | verified | [statements.inc:1463](../../../src/frontend/ts/statements.inc#L1463) | `lower_loop` | `for (let i = ...)` allocates one shared cell across iterations (`3 3 3` instead of `0 1 2`). | Allocate fresh per-iteration cell when `let` var is captured. |
| TS-07 | **RED** | source | [hoisting.inc:38](../../../src/frontend/ts/hoisting.inc#L38) | `hoist_js_locals` | Skips local `function` hoisting in `.ts` without `var`, double-emits with `var`. | Always hoist function-scoped `function` decls in `.ts` & `.js`. |
| TS-08 | **RED** | source | [expressions.inc:291](../../../src/frontend/ts/expressions.inc#L291) | `operand` | Unary `+`/`-` and bitwise ops reject `string`/`boolean` (`+"42"`, `+true`). | Route through `ToNumber` (`__cf_ts_number`). |
| TS-09 | **RED** | source | [promises.inc:3](../../../src/frontend/ts/promises.inc#L3) | `promise_method` | `async`/`await` runs synchronously with no microtask queue; `Promise.race`/`any` missing. | Add microtask queue + coroutine suspension for `await`. |
| TS-10 | **RED** | source | [exceptions.inc:78](../../../src/frontend/ts/exceptions.inc#L78) | `run_cleanups` | Early `return`/`throw`/`break` in `finally` leaks `try` locals, return value, and `error`. | Release `try` locals, pending return, and caught error on transfer. |
| TS-11 | **RED** | verified | [calls.inc:646](../../../src/frontend/ts/calls.inc#L646) | `parse_math_call` | `Math` misses `sqrt`/`PI`/etc; `1 ** Infinity` returns `1` instead of `NaN`. | Add standard `Math` ops and ECMA `__cf_ts_pow`. |
| TS-12 | **RED** | source | [statements.inc:1896](../../../src/frontend/ts/statements.inc#L1896) | `lower_statement` | Labeled statements/`break`/`continue` and top-level `do..while` unsupported. | Track labels on `TsControl` and allow top-level `do..while`. |
| TS-13 | **RED** | source | [patterns.inc:36](../../../src/frontend/ts/patterns.inc#L36) | `bind_pattern` | Destructuring lacks nested patterns, rest elements, and top-level destructuring. | Recursive `bind_pattern`, rest elements, and general top-level destructuring. |
| TS-14 | **ORANGE** | source | [lexer.inc:8](../../../src/frontend/ts/lexer.inc#L8) | `keyword` | `console` hardcoded as keyword; no string `\` continuations; ASCII-only idents. | Treat `console` as identifier with global fallback. |
| TS-15 | **ORANGE** | source | [ts.c:28](../../../src/frontend/ts/ts.c#L28) | `ts_die` | Longjmps to `ts_restart` during `ts_inferring`, double-compiling every user error. | Separate speculative bailout from fatal `ts_die()`. |
| TS-16 | **ORANGE** | source | [packages.inc:6](../../../src/frontend/ts/packages.inc#L6) | `ts_source_file` | `stat()`/`realpath()` probe paths before `cf_safe_check_read` (existence oracle). | Gate `ts_source_file` with `cf_safe_read_allowed()`. |
| TS-17 | **GREY** | source | [parallel.inc:536](../../../src/frontend/ts/parallel.inc#L536) | `try_emit_ts_parallel_binrec` | ~500 LOC of syntactic benchmark pattern matchers in frontend vs IR passes. | See Open Design Decisions. |
| TS-18 | **GREEN** | source | [ts_json.c:43](../../../src/frontend/ts/ts_json.c#L43) | `json_intern` | Clean SWAR UTF-16 JSON parser with depth/overflow guards & exact `ts_number.h`. | Already GREEN. |

## GREY / Open Design Decisions

- Keeping token-level benchmark pattern matchers vs moving to IR passes (`TS-17`).
- Synchronous-only `async`/`await` vs adding a microtask queue (`TS-09`).
- `tsc`-strict typing vs full JS `ToNumber` coercion (`TS-08`).
