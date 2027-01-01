# `c` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/c/` (18 files, ~38,779 LOC). Cross-references [docs/compiler-audit.md](../../../docs/compiler-audit.md) (A01–D06, R01–R08, L01–L12) without duplicating already-tracked API/linker/optimizer findings.
- **Tests:** `tests/frontends/c/`, `tests/core/`
- **Overall verdict:** **RED** (broad, mature C99/C11/GNU feature surface and strong scoping/bitfields, but **4 BLACK** silent-wrong-codegen/SIGSEGV bugs in expression/type lowering, **8 RED** C99 constraint bugs, **5 ORANGE** debts, **1 GREY**)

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
| C-01 | **BLACK** | verified | [c_synth_expr.inc:5709](../../../src/frontend/c/c_synth_expr.inc#L5709) | `synth_cond_tail` | GNU `cond ?: alt` unconditionally evaluates `alt` via `OP_MUX` (executes side effects / NULL SIGSEGV). | Lower via branching path unless `alt` is proven trap/effect-free. |
| C-02 | **BLACK** | source | [c_synth_expr.inc:5681](../../../src/frontend/c/c_synth_expr.inc#L5681) | `expr_tokens_are_pure` | Allows `TOK_STAR` after `)` as multiply -> speculatively derefs NULL in `p ? (int)*p : 0`. | Reject `TOK_STAR` after `)` or defer to IR if-conversion. |
| C-03 | **BLACK** | verified | [c_synth.c:951](../../../src/frontend/c/c_synth.c#L951) | `coerce_wire` | Pointer->narrow-int skips truncation (`((unsigned char)&x) > 255 == 1`); ptr<->float unchecked. | Truncate/sign-extend narrow ints; reject ptr<->float. |
| C-04 | **BLACK** | source | [c_synth_expr.inc:5916](../../../src/frontend/c/c_synth_expr.inc#L5916) | `synth_assign` | Struct assign/init/arg skips type check before `emit_object_copy` (`a = 42` -> SIGSEGV). | Enforce identical struct/union tags per C99 §6.5.16.1. |
| C-05 | **RED** | source | [c_lexer.c:898](../../../src/frontend/c/c_lexer.c#L898) | `substitute_macro` | `##` pre-expands function-like args and injects space (`CAT(X_, ID(1))` -> `X_ 42`). | Substitute `##` operands unexpanded per C99 §6.10.3.3. |
| C-06 | **RED** | source | [c_decl.c:310](../../../src/frontend/c/c_decl.c#L310) | `cf_parse_array_dimensions` | Blindly casts `int64_t` bound to `uint32_t` (`int a[0x100000001LL]` -> `sizeof == 4`). | Reject negative or `> UINT32_MAX` bounds. |
| C-07 | **RED** | source | [c_decl.c:1164](../../../src/frontend/c/c_decl.c#L1164) | `parse_struct_body` | Accepts incomplete and `void` struct/union members (`struct S { struct S self; };`). | Require complete object types for non-flexible members. |
| C-08 | **RED** | verified | [c_synth_expr.inc:5427](../../../src/frontend/c/c_synth_expr.inc#L5427) | `synth_binary_op` | `OP_FCMP` returns `word_int_type` (`long`, 8B) instead of `int` (4B). | Return `cf_int_type(false)` per C99 §6.5.8/§6.5.9. |
| C-09 | **RED** | source | [c_synth_expr.inc:5360](../../../src/frontend/c/c_synth_expr.inc#L5360) | `synth_binary_op` | Fails to reject `int - ptr` and `ptr + ptr`. | Enforce C99 §6.5.6 pointer arithmetic constraints. |
| C-10 | **RED** | verified | [c_synth_expr.inc:334](../../../src/frontend/c/c_synth_expr.inc#L334) | `check_call_arity` | `if (num_params == 0) return;` skips arity checks for `f(void)` (`f(1, 2, 3)` compiles). | Rely solely on `if (no_prototype) return;`. |
| C-11 | **RED** | verified | [c_synth_expr.inc:5892](../../../src/frontend/c/c_synth_expr.inc#L5892) | `synth_assign` | `const` qualification never checked on assignment or `++`/`--`. | Enforce `const_quals` on lvalue writes. |
| C-12 | **RED** | source | [c_synth_stmt.inc:2409](../../../src/frontend/c/c_synth_stmt.inc#L2409) | `synth_stmt_value` | `break`/`continue`/`goto` skip `__attribute__((cleanup(...)))` destructors. | Emit `emit_cleanup_calls(target_local_count)` on scope exits. |
| C-13 | **ORANGE** | source | [c_synth_stmt.inc:2188](../../../src/frontend/c/c_synth_stmt.inc#L2188) | `synth_stmt_value` | `switch` allows floats/pointers and silently drops duplicate `case` values. | Require integer controlling expr and diagnose duplicate `case`. |
| C-14 | **ORANGE** | source | [c_synth_init.inc:450](../../../src/frontend/c/c_synth_init.inc#L450) | `add_vla_local_var` | VLAs lower as mutable `alloca` pointers leaking stack in loops. | Reject VLA assignment; emit stack save/restore at block exit. |
| C-15 | **ORANGE** | source | [c_synth.c:2063](../../../src/frontend/c/c_synth.c#L2063) | `const_binary` | Constant-expr div/mod by 0 folds to `0` unless `--overflow-checks`. | Always diagnose div/mod by 0 in evaluated const exprs. |
| C-16 | **ORANGE** | source | [c_synth_expr.inc:4977](../../../src/frontend/c/c_synth_expr.inc#L4977) | `synth_unary` | `(void)expr` returns `int` `0` instead of `TY_VOID`. | Return `TY_VOID` and reject in value contexts. |
| C-17 | **ORANGE** | source | [c_lexer.c:1498](../../../src/frontend/c/c_lexer.c#L1498) | `include_candidate` | Calls `stat()` before `cf_safe_read_allowed()`; 2 raw `getenv()` calls. | Check policy before `stat()` and use `cf_safe_getenv()`. |
| C-18 | **GREY** | source | [c_synth_internal.h:158](../../../src/frontend/c/c_synth_internal.h#L158) | `expect_tok` | Single-pass fail-fast `cf_die` ignores `--max-errors`/`--recover-check`. | Decide whether C stays fail-fast or gains recovery. |

## GREY / Open Design Decisions

- Fail-fast `cf_die` vs multi-error recovery (`C-18`).
- Frontend token-level `OP_MUX` speculation (`C-01`/`C-02`) vs delegating to `opt_ifconv.inc`.
