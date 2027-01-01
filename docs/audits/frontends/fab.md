# `fab` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/fab/fab.h`, `fab_lexer.c`, `fab_synth.c` (1,801 LOC), `PLAN.md`
- **Tests:** `tests/frontends/fab/test_fab.py`
- **Overall verdict:** **BLACK** (prototype token-to-C-text transpiler with **no AST, no type checker, no scope/lifetime model**; **4 BLACK**, **10 RED**, **9 ORANGE**, **0 GREEN**, **1 GREY**)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **ORANGE** | Handles indentation/comments/hex; unterminated string accepted silently (`FAB-13`); no exponent lexing (`FAB-19`); `group_depth` ignores delimiter kind (`FAB-20`). |
| Parsing / AST | **RED** | No AST. `emit_expr` has `default: break;` dropping unknown tokens (`1 ? 2` → `12`) (`FAB-03`). |
| Scoping / Names | **RED** | Unscoped `#define` module imports (`FAB-14`); `pub` discarded (`FAB-18`); block-local `defers[16]` skipped on nested returns (`FAB-09`). |
| Types / Checking | **RED** | String-based types only; `:=` forces `int64_t` (`FAB-05`); `Result[T, E]`/`stack[T]` ignore type args (`FAB-06`); pipelines force `int64_t` (`FAB-10`). |
| Control Flow | **RED** | `defer` runs **before** return expression (use-after-free, `FAB-02`); `when` skips exhaustiveness for user enums (`FAB-12`). |
| Functions / Closures | **RED** | Missing arguments on free functions silently pad with `0` (`FAB-08`); no closures. |
| Aggregates / Memory | **BLACK** | Unconditional `*T` → `T * restrict` UB (`FAB-01`); unchecked `data[256]` stack (`FAB-04`); struct field defaults dropped (`FAB-07`). |
| Errors / Diagnostics | **RED** | Fails open silently on dropped tokens, unterminated strings, missing args, dropped defaults, non-exhaustive enums, `sb_printf` >1023B. |
| Runtime / IR Lowering | **ORANGE** | Lowers into `cf_compile_pipeline`, but loses source semantics via manufactured `restrict` and hardcoded `int64_t` helpers. |
| Test Coverage | **ORANGE** | Happy-path suite only; lacks negative tests for every BLACK/RED item below. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| FAB-01 | **BLACK** | source | [fab_synth.c:126](../../../src/frontend/fab/fab_synth.c#L126) | `map_type` | Unconditionally maps `*T` to `T * restrict`, causing silent UB on aliasing pointers. | Emit plain `T *` unless non-aliasing is proven/declared. |
| FAB-02 | **BLACK** | verified | [fab_synth.c:777](../../../src/frontend/fab/fab_synth.c#L777) | `parse_block` | `return` emits `defer` **before** evaluating return expression (use-after-free: `exit=3` instead of `42`). | Evaluate return expr to temp, run LIFO defers, then return temp. |
| FAB-03 | **BLACK** | verified | [fab_synth.c:534](../../../src/frontend/fab/fab_synth.c#L534) | `emit_expr` | `default: break;` silently drops unrecognized tokens (`1 ? 2` compiles as `12`). | Reject unexpected tokens with `cf_die`. |
| FAB-04 | **BLACK** | source | [fab_synth.c:1555](../../../src/frontend/fab/fab_synth.c#L1555) | `fab_compile_pipeline` | `_fab_stack_int64_t` helpers perform zero bounds checks on fixed `data[256]`. | Add bounds checks or growable storage. |
| FAB-05 | **RED** | verified | [fab_synth.c:1116](../../../src/frontend/fab/fab_synth.c#L1116) | `parse_block` | `:=` unconditionally binds `int64_t` (truncates `1.5` to `1`). | Infer type from RHS AST node. |
| FAB-06 | **RED** | verified | [fab_synth.c:149](../../../src/frontend/fab/fab_synth.c#L149) | `map_type` | `Result[T, E]` and `stack[T]` ignore type args and hardcode `int64_t`/`const char *`. | Monomorphize per type arg or fail closed. |
| FAB-07 | **RED** | verified | [fab_synth.c:1508](../../../src/frontend/fab/fab_synth.c#L1508) | `parse_top` | Struct field defaults parsed into `skip` and freed without saving (`Point().x` → `0`). | Save validated defaults or reject until supported. |
| FAB-08 | **RED** | verified | [fab_synth.c:285](../../../src/frontend/fab/fab_synth.c#L285) | `emit_args` | Missing args error only on methods; free functions silently pad with `0`. | Fail closed for all functions when no default exists. |
| FAB-09 | **RED** | verified | [fab_synth.c:758](../../../src/frontend/fab/fab_synth.c#L758) | `parse_block` | `defers[16]` is block-local; early `return` from nested `if`/loop skips enclosing defers. | Function-wide defer stack tagged by lexical depth. |
| FAB-10 | **RED** | verified | [fab_synth.c:588](../../../src/frontend/fab/fab_synth.c#L588) | `emit_loop_pipeline` | Accumulator hardcoded to `int64_t` (truncates `[float] | sum`). | Derive accumulator type from source element type. |
| FAB-11 | **RED** | verified | [fab_synth.c:388](../../../src/frontend/fab/fab_synth.c#L388) | `emit_comptime` | Only folds 2-literal `+`/`-`/`*`; silently falls back to runtime otherwise. | Full const-eval pass or fail closed. |
| FAB-12 | **RED** | verified | [fab_synth.c:927](../../../src/frontend/fab/fab_synth.c#L927) | `parse_block` | `when` omits exhaustiveness check for user-defined enums. | Track matched variants per enum type. |
| FAB-13 | **RED** | verified | [fab_lexer.c:59](../../../src/frontend/fab/fab_lexer.c#L59) | `scan_string` | Unterminated string literal silently accepted as `FAB_STR` to EOF. | Emit `cf_die("unterminated string literal")`. |
| FAB-14 | **RED** | source | [fab_synth.c:1156](../../../src/frontend/fab/fab_synth.c#L1156) | `parse_use` | Emits global unscoped `#define` aliases and loads whole module. | Proper module symbol/export tables. |
| FAB-15 | **ORANGE** | source | [fab_synth.c:91](../../../src/frontend/fab/fab_synth.c#L91) | `sb_printf` | Fixed `tmp[1024]` silently truncates formatted output >1023B. | Two-pass `vsnprintf` + dynamic grow. |
| FAB-16 | **ORANGE** | source | [fab_synth.c:1496](../../../src/frontend/fab/fab_synth.c#L1496) | `parse_top` | Fixed caps (`structs[32]`, `fnames[16]`, `enum_vars[64]`) silently drop metadata. | Dynamic arrays or fail closed. |
| FAB-17 | **ORANGE** | source | [fab_synth.c:1176](../../../src/frontend/fab/fab_synth.c#L1176) | `parse_use` | `ftell(mf)` cast to `size_t` without checking `< 0`. | Check `msz < 0` and read errors. |
| FAB-18 | **ORANGE** | source | [fab_synth.c:1354](../../../src/frontend/fab/fab_synth.c#L1354) | `parse_top` | `pub` modifier parsed and discarded (two sites). | Enforce visibility across modules. |
| FAB-19 | **ORANGE** | source | [fab_lexer.c:20](../../../src/frontend/fab/fab_lexer.c#L20) | `scan_number` | Caps at 127B, no exponent lexing or overflow detection. | Support exponents and overflow check. |
| FAB-20 | **ORANGE** | source | [fab_lexer.c:105](../../../src/frontend/fab/fab_lexer.c#L105) | `fab_lex` | `group_depth` doesn't match `()` vs `[]`; `\r` resets `indent`. | Delimiter stack; reset `indent` on `\n` only. |
| FAB-21 | **ORANGE** | source | [fab_synth.c:976](../../../src/frontend/fab/fab_synth.c#L976) | `parse_block` | `cases` columns and destructuring hardcode `int64_t`. | Infer types from expressions. |
| FAB-22 | **ORANGE** | source | [fab_synth.c:1472](../../../src/frontend/fab/fab_synth.c#L1472) | `parse_top` | Struct body accepts `use`/`test` directives. | Restrict struct body to fields and methods. |
| FAB-23 | **ORANGE** | source | [fab_synth.c:1485](../../../src/frontend/fab/fab_synth.c#L1485) | `parse_top` | Reads `toks[pos+1]` relying on EOF sentinel. | Guard `p->pos + 1 < p->count`. |
| FAB-24 | **GREY** | source | [fab_lexer.c:137](../../../src/frontend/fab/fab_lexer.c#L137) | `fab_lex` | Both `..` and `..<` lex to `FAB_DOTDOT`. | See Open Design Decisions. |

## Verified Repro Snippets (BLACK / RED)

- **FAB-02 (BLACK):** `p = malloc(4); p[0] = 42; defer free(p); return p[0]` → `rc=3` (expected `42`).
- **FAB-03 (BLACK):** `x: i32 = 1 ? 2; return x` → `rc=12` (expected compile error).
- **FAB-05 (RED):** `x := 1.5; if x != 1: return 1; return 0` → `rc=0` (expected `1`).
- **FAB-07 (RED):** `struct Point { x: int = 10 }; return Point().x` → `rc=0` (expected `10`).
- **FAB-08 (RED):** `add(a: int, b: int) -> int = a + b; return add(42)` → `rc=42` (expected compile error).
- **FAB-12 (RED):** Non-exhaustive `when` on user enum `Color` → `rc=0` (expected compile error).
- **FAB-13 (RED):** `s: str = "unterminated` → `rc=0` (expected compile error).

## GREY / Open Design Decisions

- **Replace vs patch (`PLAN.md`):** Decide how many BLACK/RED fixes to patch into `fab_synth.c` vs replacing it directly with the planned typed AST/checker.
- **`..` vs `..<` (`FAB-24`):** Keep `..` as alias for half-open `..<`, or separate them.
