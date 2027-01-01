# `ada` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/ada/ada.c` (706 LOC), `src/frontend/ada/ROADMAP.md`
- **Tests:** `tests/frontends/ada/test_ada.py`
- **Overall verdict:** **ORANGE** (clean protected-object monitor lowering, **0 BLACK**, **6 RED** semantic bugs from missing type system/keyword table/AST, **5 ORANGE** debts)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **ORANGE** | Clean case-insensitive lexer; missing real/char literals, `=>`, `**`, and **no reserved keyword table** (`ADA-05`). |
| Parsing / AST | **ORANGE** | No AST — single-pass direct C emission; clean line diagnostics and nesting guard (`depth > 128`). |
| Scoping / Names | **ORANGE** | Lexical scoping works for nested blocks/loops/fields; keywords collide with identifiers (`ADA-05`). |
| Types / Checking | **RED** | All 6 scalar types erase to `int64_t`; no type/range checks; protected conformance skips names/types/modes (`ADA-03`, `ADA-04`). |
| Control Flow | **RED** | `if`/`while`/`exit when` accept non-Booleans; relational chaining `1 < 2 < 3` allowed (`ADA-06`); unary `-` precedence bug (`ADA-01`). |
| Functions / Closures | **RED** | Falling off the end of a `function` without `return` silently returns `0` (`ADA-02`). |
| Aggregates / Memory | **ORANGE** | No arrays/records/access types (rejected cleanly). Protected instances have independent state and safe cleanup (`ADA-12`). |
| Errors / Diagnostics | **ORANGE** | Clear `cf_die` messages; several semantic errors pass silently (`ADA-02`, `ADA-03`, `ADA-04`, `ADA-05`, `ADA-06`). |
| Runtime / IR Lowering | **ORANGE** | Clean C lowering via `cf_compile_pipeline()`. `ada_mod` lacks zero-div/`INT64_MIN % -1` guard (`ADA-08`). |
| Test Coverage | **ORANGE** | Good monitor/task tests; lacks negative tests for precedence, missing return, type mixing, conformance, chaining. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| ADA-01 | **RED** | verified | [ada.c:250](../../../src/frontend/ada/ada.c#L250) | `expr` | Unary `-`/`+` recurse at prec `5` above `*`/`/`/`mod`/`rem` (`4`); `-7 mod 3` yields `2` instead of `-1`. | Move unary `-`/`+` below multiplying ops (prec `3`/`4`, matching Ada RM 4.5). |
| ADA-02 | **RED** | verified | [ada.c:563](../../../src/frontend/ada/ada.c#L563) | `body` | Every `FUNC` initializes `result=0` and falls through returning `0` on missing `return`. | Perform return-path analysis or trap with `Program_Error` on fallthrough. |
| ADA-03 | **RED** | verified | [ada.c:127](../../../src/frontend/ada/ada.c#L127) | `scalar` | Validates type name then discards it; `Boolean`/`Integer` mix, `if 5 then`, `Natural := -5` all compile. | Store type tags on symbols/exprs; check compatibility, Boolean conditions, and ranges. |
| ADA-04 | **RED** | verified | [ada.c:551](../../../src/frontend/ada/ada.c#L551) | `body` | Protected conformance checks only `(arity, refs)`, ignoring param names, types, return type, and `out` vs `in out`. | Record full parameter/return signature on spec `Symbol` and verify in `body()`. |
| ADA-05 | **RED** | verified | [ada.c:113](../../../src/frontend/ada/ada.c#L113) | `name` | No reserved keyword table; `if : Integer := 7; Put_Line (if);` compiles and prints `7`. | Reject Ada reserved words in `name()`. |
| ADA-06 | **RED** | verified | [ada.c:236](../../../src/frontend/ada/ada.c#L236) | `expr` | Relational ops are left-associative; `1 < 2 < 3` compiles as `(1 < 2) < 3` (`1`). | Reject chained relational ops per Ada RM 4.5. |
| ADA-07 | **ORANGE** | verified | [ada.c:313](../../../src/frontend/ada/ada.c#L313) | `output` | `Put_Line` omits `Long_Integer'Image` / `Long_Long_Integer'Image` despite `scalar()` accepting them. | Support `'Image` for all accepted scalar types. |
| ADA-08 | **ORANGE** | source | [ada.c:695](../../../src/frontend/ada/ada.c#L695) | `ada_compile_pipeline` | `ada_mod` runs `a%b` without checking `b == 0` or `INT64_MIN % -1`. | Guard zero-divisor and `INT64_MIN % -1` with `Constraint_Error`. |
| ADA-09 | **ORANGE** | verified | [ada.c:240](../../../src/frontend/ada/ada.c#L240) | `expr` | `and`/`or` lower to bitwise `&`/`|` while `xor` lowers to `!=`. | Enforce Boolean operands (or normalize to `0`/`1`) consistently. |
| ADA-10 | **ORANGE** | source | [ada.c:26](../../../src/frontend/ada/ada.c#L26) | `Parser` | Fixed `symbols[1024]`, 32 params, `depth > 128` (all fail cleanly). | Grow `symbols` dynamically via `CF_VEC` when lifting limits. |
| ADA-11 | **ORANGE** | source | [ada.c:459](../../../src/frontend/ada/ada.c#L459) | `declaration` | Grouped declaration initializer replay backtracks raw token pointers. | Parse declarations/exprs into an AST before lowering. |
| ADA-12 | **GREEN** | source | [ada.c:433](../../../src/frontend/ada/ada.c#L433) | `instance` | Independent protected instance state, mutex/condvar init & destroy on every return path via `done:`. | Already solid for single-mutex subset. |

## Verified Repro Snippets (RED)

- **ADA-01:** `Put_Line (-7 mod 3); Put_Line (-(7 mod 3));` → `2` / `-1` (expected `-1` / `-1`).
- **ADA-02:** `function F return Integer is begin null; end F; Put_Line (F);` → `0` (expected compile error or `Program_Error`).
- **ADA-03:** `X : Integer := True; B : Boolean := 42; if 5 then Put_Line (X + B); end if;` → `43` (expected compile error).
- **ADA-04:** Protected spec `(X : Integer)` vs body `(Y : Boolean)` and `out` vs `in out` both compile cleanly (`99`, `5`).
- **ADA-05:** `if : Integer := 7; Put_Line (if);` → `7` (expected compile error).
- **ADA-06:** `if 1 < 2 < 3 then Put_Line (1); else Put_Line (0); end if;` → `1` (expected compile error).

## GREY / Open Design Decisions

- Direct CFabric IR lowering vs continuing C-text lowering via `cf_compile_pipeline()`.
- Concurrent-reader locking (`pthread_rwlock_t`) and FIFO entry queues vs single `pthread_mutex_t` + `cond_broadcast`.
