# `holyc` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/holyc/` (10 C/H files, ~5,217 LOC)
- **Tests:** `tests/frontends/holyc/test_holyc.py`
- **Overall verdict:** **ORANGE** (genuine compiler pipeline & direct IR lowering with **3 BLACK** bugs, **8 RED** bugs, **7 ORANGE** debts — `#exe` is properly blocked under `--safe`, though `fopen`/`stat` precede `--safe` checks in `lex.c`)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **ORANGE** | Real tokenizer + comment hints; `0x`/`0b` with no digits lex as `0` (`HOLYC-14`); `fopen`/`stat` precede `--safe` (`HOLYC-07`). |
| Parsing / AST | **ORANGE** | Genuine HolyC recursive descent; `lock` dropped (`HOLYC-10`); `Cd` misfires in `for()` (`HOLYC-11`); duplicate `default:` (`HOLYC-15`). |
| Scoping / Names | **RED** | Good lexical hash-bucket scoping, but redecl overwrites `fn->ty`/`is_extern` (`HOLYC-09`) and `parse_class` mutates existing `HcType` (`HOLYC-08`). |
| Types / Checking | **RED** | `1 - ptr` swaps to `ptr - 1` (`HOLYC-05`); `ptr + ptr` accepted; `class`/`U0` -> `I64` unchecked (`HOLYC-06`). |
| Control Flow | **GREEN** | Genuine lowering of sub-switches (`start:`/`end:`), `try`/`catch` with `can_throw` fixed-point analysis, range-for, `goto`. |
| Functions / Closures | **ORANGE** | Defaults, `lastclass`, HolyC variadics, sret returns work; class-returning falloff emits NULL -> SIGSEGV (`HOLYC-03`). |
| Aggregates / Memory | **RED** | Packed/aligned layout & sub-int views work; negative `$$ = -N;` causes OOB stack/global write (SIGBUS) (`HOLYC-02`). |
| Errors / Diagnostics | **ORANGE** | Good file/line diagnostics; mutual macro recursion hangs forever (`HOLYC-01`); `ExeStreamSet(NULL)` crashes (`HOLYC-04`). |
| Runtime / IR Lowering | **ORANGE** | Clean direct IR + `#exe` JIT + inline `asm`; WASM/RV32 `%d` varargs mismatch (`HOLYC-16`); x64 sub-reg alias blind spot (`HOLYC-17`). |
| Test Coverage | **GREEN** | Strong 543-line suite covering JIT, AOT, `#exe` (incl. Verilog), inline `asm`, and `libcfabric`. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| HOLYC-01 | **BLACK** | source | [lexpp.c:50](../../../src/frontend/holyc/lexpp.c#L50) | `expand_macro` | Mutual macro recursion (`#define A B` / `B A`) hangs infinitely with zero arena growth. | Maintain proper hideset / active-expansion stack. |
| HOLYC-02 | **BLACK** | source | [parse.c:2199](../../../src/frontend/holyc/parse.c#L2199) | `parse_class` | Negative `$$ = -N;` produces negative offsets without base shift -> OOB write / SIGBUS. | Reject negative `$$` or track/apply `neg_offset` in `lower.c`. |
| HOLYC-03 | **BLACK** | source | [lower.c:552](../../../src/frontend/holyc/lower.c#L552) | `emit_return` | Falling off or bare `return;` in class-returning function returns NULL -> caller SIGSEGV. | Reject bare `return;` and return `__sret` on falloff. |
| HOLYC-04 | **RED** | source | [lexpp.c:360](../../../src/frontend/holyc/lexpp.c#L360) | `hc_lex_preprocess` | `ExeStreamSet(NULL)` + directive leaves `last->next == NULL` -> SIGSEGV. | Substitute `new_eof` when stream is NULL and null-guard `last->next`. |
| HOLYC-05 | **RED** | verified | [parse.c:506](../../../src/frontend/holyc/parse.c#L506) | `new_binary` | `1 - ptr` silently swaps to `ptr - 1`; `ptr + ptr` silently accepted as `I64`. | Reject `int - ptr` and `ptr + ptr`; only commute `ND_ADD`. |
| HOLYC-06 | **RED** | source | [parse.c:658](../../../src/frontend/holyc/parse.c#L658) | `new_assign` | Assigning `HC_CLASS` or `U0` to `I64` silently stores address/`0`. | Enforce scalar/class/void type checking in parser. |
| HOLYC-07 | **RED** | source | [lex.c:349](../../../src/frontend/holyc/lex.c#L349) | `hc_search_include` | Calls `fopen`/`stat` before `--safe` policy check (`lex.c:24,349`), creating host path oracle. | Check `cf_safe_read_allowed` before any `fopen`/`stat`. |
| HOLYC-08 | **RED** | source | [parse.c:2149](../../../src/frontend/holyc/parse.c#L2149) | `parse_class` | Redefining a class/union silently overwrites `HcType` layout in place. | Track `bool defined` and reject duplicate definitions. |
| HOLYC-09 | **RED** | source | [parse.c:2283](../../../src/frontend/holyc/parse.c#L2283) | `parse_func` | Redeclaring/defining overwrites `fn->ty`/`is_extern`, losing forward defaults and clobbering defs. | Merge prior defaults and preserve `body != NULL`. |
| HOLYC-10 | **RED** | verified | [parse.c:2018](../../../src/frontend/holyc/parse.c#L2018) | `stmt` | `lock { ... }` silently dropped without locking or diagnostic. | Lower to atomic/mutex or fail closed. |
| HOLYC-11 | **RED** | source | [lexpp.c:454](../../../src/frontend/holyc/lexpp.c#L454) | `hc_lex_preprocess` | Top-level `Cd()` check omits `parens == 0`, eating `Cd()` inside `for()` headers. | Require `braces == 0 && parens == 0 && brackets == 0`. |
| HOLYC-12 | **ORANGE** | source | [lexpp.c:176](../../../src/frontend/holyc/lexpp.c#L176) | `pp_expr` | `#if` evaluates `&&`/`||` eagerly; unchecked `INT64_MIN / -1` UB. | Short-circuit `#if` and guard signed division/overflow. |
| HOLYC-13 | **ORANGE** | source | [lexpp.c:335](../../../src/frontend/holyc/lexpp.c#L335) | `hc_lex_preprocess` | No `#include` depth limit; `#define` accepts newline before name. | Add depth cap (e.g. 64) and require `!arg->at_bol`. |
| HOLYC-14 | **ORANGE** | source | [lex.c:224](../../../src/frontend/holyc/lex.c#L224) | `hc_tokenize` | `0x`/`0b` with 0 digits lex as `0`; >8B char literal truncates. | Require digits after prefix; diagnose >8B char literals. |
| HOLYC-15 | **ORANGE** | source | [parse.c:1721](../../../src/frontend/holyc/parse.c#L1721) | `switch_stmt` | Silently allows duplicate `default:` and duplicate/overlapping `case`. | Track `has_default` and check duplicate/overlapping cases. |
| HOLYC-16 | **ORANGE** | source | [lower.c:343](../../../src/frontend/holyc/lower.c#L343) | `decimal_print` | WASM/RV32 passes 64-bit `I64` to `%d` varargs. | Narrow `%d` args to `I32` or rewrite format to `%lld`. |
| HOLYC-17 | **ORANGE** | source | [asm.c:109](../../../src/frontend/holyc/asm.c#L109) | `bind_locals` | Narrow inline-asm ISA; x64 sub-reg alias blind spot; missing RV64 callee-saved check. | Normalize register aliases and add RV64 checks. |
| HOLYC-18 | **ORANGE** | source | [exe.c:85](../../../src/frontend/holyc/exe.c#L85) | `hc_exe_run` | Fixed 1 MiB `#exe` stream, hardcoded `exe.hc` `HcToken` offsets. | Add `_Static_assert`s on `HcToken` offsets. |

## GREY / Open Design Decisions

- `#exe` execution under `--emit-only` / `--verilog` without `--safe`.
- Implementing TempleOS `neg_offset` vs rejecting negative `$$` offsets (`HOLYC-02`).
- `lock { ... }` fail-closed vs lowering to `OP_ATOMIC_*` (`HOLYC-10`).
