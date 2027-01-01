# `c` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/c/` (18 files, ~38,779 LOC). Cross-references [docs/compiler-audit.md](../../../docs/compiler-audit.md) (A01–D06, R01–R08, L01–L12) without duplicating already-tracked API/linker/optimizer findings.
- **Tests:** `tests/frontends/c/`, `tests/core/`
- **Overall verdict:** **GREEN (with 4 minor ORANGE debts)** — All **4 `BLACK`**, **8 `RED`**, and `--safe` (`C-17`) findings are **FIXED & VERIFIED** (`tests/frontends/c/test_audit_fixes.py`, 12/12 passing + all `tests/frontends/c/` and `tests/core/` passing).

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **RED** | Solid `#if` evaluator, but `##` pre-expands function-like args and injects space (`C-05`); `stat()` precedes `--safe` check (`C-17`). |
| Parsing / AST | **ORANGE** | Direct token-to-IR; array bounds truncate to `uint32_t` (`C-06`); incomplete/`void` struct members accepted (`C-07`). |
| Scoping / Names | **GREEN** | Block shadowing, `for`-init scoping, tag/typedef shadowing, block-scope `static`, `goto` label checks all solid. |
| Types / Checking | **BLACK** | Pointer->narrow-int skips truncation (`C-03`); struct assign/arg skips type check -> SIGSEGV (`C-04`); `OP_FCMP` returns `long` (`C-08`); `int - ptr`/`ptr + ptr` compile (`C-09`); `const` ignored (`C-11`); `(void)expr` yields `int` (`C-16`). |
| Control Flow | **BLACK** | GNU `?:` unconditionally evaluates RHS (`C-01`); ternary purity speculatively derefs `(int)*p` (`C-02`); `break`/`continue`/`goto` skip `__cleanup__` (`C-12`); `switch` allows floats & dup cases (`C-13`). |
| Functions / Closures | **RED** | `f(void)` skips arity check (`C-10`); scalar-to-struct args SIGSEGV (`C-04`). |
| Aggregates / Memory | **RED** | Bitfields are solid; struct assign/init lacks type check (`C-04`); incomplete/`void` fields (`C-07`); VLAs lower as mutable loop-leaking `alloca` (`C-14`). |
| Errors / Diagnostics | **ORANGE** | Clear line-numbered `cf_die`, zero error recovery (`C-18`). |
| Runtime / IR Lowering | **ORANGE** | Clean netlist emission; ARM64 batching coupling already tracked in `compiler-audit.md` D02. |
| Test Coverage | **ORANGE** | Strong positive/core tests; lacks negative C99 constraint tests. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| C-01 | **GREEN** (fixed) | verified | [c_synth_expr.inc](../../../src/frontend/c/c_synth_expr.inc) | `synth_cond_tail` | Lowered GNU `cond ?: alt` through short-circuiting branch path. | Verified by `test_c01_gnu_elvis_short_circuits`. |
| C-02 | **GREEN** (fixed) | verified | [c_synth_expr.inc](../../../src/frontend/c/c_synth_expr.inc) | `expr_tokens_are_pure` | Removed `TOK_RPAREN` before `TOK_STAR` so `(int)*p` is never speculatively dereferenced. | Verified by `test_c02_ternary_cast_deref_not_speculated`. |
| C-03 | **GREEN** (fixed) | verified | [c_synth.c](../../../src/frontend/c/c_synth.c) | `coerce_wire` | Truncates ptr→narrow-int and rejects ptr↔float conversions. | Verified by `test_c03_ptr_to_narrow_int_truncates_and_rejects_float`. |
| C-04 | **GREEN** (fixed) | verified | [c_synth_expr.inc](../../../src/frontend/c/c_synth_expr.inc) | `synth_assign` / `coerce_wire` | Enforced struct/union tag equality on assign, init, return, and call args. | Verified by `test_c04_struct_type_mismatch_rejected`. |
| C-05 | **GREEN** (fixed) | verified | [c_lexer.c](../../../src/frontend/c/c_lexer.c) | `substitute_macro` | Substitutes `##` operands unexpanded and trimmed per C99 §6.10.3.3. | Verified by `test_c05_token_paste_unexpanded_args`. |
| C-06 | **GREEN** (fixed) | verified | [c_decl.c](../../../src/frontend/c/c_decl.c) | `cf_parse_array_dimensions` | Rejects negative or `> UINT32_MAX` array bounds. | Verified by `test_c06_array_bound_range_checked`. |
| C-07 | **GREEN** (fixed) | verified | [c_decl.c](../../../src/frontend/c/c_decl.c) | `parse_struct_body` | Rejects incomplete and `void` struct/union members. | Verified by `test_c07_incomplete_and_void_struct_members_rejected`. |
| C-08 | **GREEN** (fixed) | verified | [c_synth_expr.inc](../../../src/frontend/c/c_synth_expr.inc) | `synth_binary_op` | `OP_FCMP` now returns `cf_int_type(false)` (`int`). | Verified by `test_c08_fcmp_result_type_is_int`. |
| C-09 | **GREEN** (fixed) | verified | [c_synth_expr.inc](../../../src/frontend/c/c_synth_expr.inc) | `synth_binary_op` | Rejects `ptr + ptr` and `int - ptr` per C99 §6.5.6. | Verified by `test_c09_invalid_pointer_arithmetic_rejected`. |
| C-10 | **GREEN** (fixed) | verified | [c_synth_expr.inc](../../../src/frontend/c/c_synth_expr.inc) | `check_call_arity` | Enforces 0 arguments on `f(void)` prototypes while keeping `f()` permissive. | Verified by `test_c10_void_prototype_arity_checked`. |
| C-11 | **GREEN** (fixed) | verified | [c_synth_expr.inc](../../../src/frontend/c/c_synth_expr.inc) | `synth_assign` | Enforces `cf_const_qualified(lv.type)` on assignments. | Verified by `test_c11_const_assignment_rejected`. |
| C-12 | **GREEN** (fixed) | verified | [c_synth_stmt.inc](../../../src/frontend/c/c_synth_stmt.inc) | `synth_stmt_value` | Tracks `s_loop_local_base` and emits `emit_cleanup_calls` on `break`/`continue`. | Verified by `test_c12_cleanup_runs_on_break_and_continue`. |
| C-13 | **ORANGE** | source | [c_synth_stmt.inc:2188](../../../src/frontend/c/c_synth_stmt.inc#L2188) | `synth_stmt_value` | `switch` allows floats/pointers and silently drops duplicate `case` values. | Require integer controlling expr and diagnose duplicate `case`. |
| C-14 | **ORANGE** | source | [c_synth_init.inc:450](../../../src/frontend/c/c_synth_init.inc#L450) | `add_vla_local_var` | VLAs lower as mutable `alloca` pointers leaking stack in loops. | Reject VLA assignment; emit stack save/restore at block exit. |
| C-15 | **ORANGE** | source | [c_synth.c:2063](../../../src/frontend/c/c_synth.c#L2063) | `const_binary` | Constant-expr div/mod by 0 folds to `0` unless `--overflow-checks`. | Always diagnose div/mod by 0 in evaluated const exprs. |
| C-16 | **ORANGE** | source | [c_synth_expr.inc:4977](../../../src/frontend/c/c_synth_expr.inc#L4977) | `synth_unary` | `(void)expr` returns `int` `0` instead of `TY_VOID`. | Return `TY_VOID` and reject in value contexts. |
| C-17 | **GREEN** (fixed) | verified | [c_lexer.c](../../../src/frontend/c/c_lexer.c) | `include_candidate` | Checks `cf_safe_read_allowed` before `stat()` and uses `cf_safe_getenv()`. | Verified by `tests/core/test_safe_mode.py` (68/68). |
| C-18 | **GREY** | source | [c_synth_internal.h:158](../../../src/frontend/c/c_synth_internal.h#L158) | `expect_tok` | Single-pass fail-fast `cf_die` ignores `--max-errors`/`--recover-check`. | Decide whether C stays fail-fast or gains recovery. |

## GREY / Open Design Decisions

- Fail-fast `cf_die` vs multi-error recovery (`C-18`).
- Frontend token-level `OP_MUX` speculation (`C-01`/`C-02`) vs delegating to `opt_ifconv.inc`.
