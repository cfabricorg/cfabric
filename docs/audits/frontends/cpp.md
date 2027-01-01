# `cpp` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/cpp/` (5 files, ~42,825 LOC)
- **Tests:** `tests/frontends/cpp/test_cpp.py` (~60 positive cases, only 1 negative test)
- **Overall verdict:** **BLACK** (broad C++17 direct-IR surface, but **8 BLACK** silent-data-loss/UAF/double-free/OOB/SIGSEGV bugs, **8 RED** core C++ semantic defects, **3 ORANGE**, **1 GREY**)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **RED** | `#if` flattens `+`/`-`/`*`/`/`/`%` and `&&`/`||`/`&`/`|`/`^` (`CPP-09`); macro arg split ignores quotes (`CPP-10`); 255B literal truncation. |
| Parsing / AST | **BLACK** | String literals `>= 192B` vanish to `""` (`CPP-01`); MI base offsets diverge from fields (`CPP-06`); `virtual` bases ignored (`CPP-12`). |
| Scoping / Names | **RED** | Legacy any-namespace fallback breaks namespace isolation (`CPP-13`). |
| Types / Checking | **RED** | `const` mutation, `= delete`, `final` unchecked (`CPP-14`); ternary `?:` takes only then-branch type (`CPP-15`); overload tie-breaking (`CPP-18`). |
| Control Flow | **BLACK** | `switch` omits `break_floors` -> double-free (`CPP-02`); `try` early exit leaks dangling `exc_head` (`CPP-03`); unmatched catch drops tag/payload (`CPP-04`); `throw` mis-runs dtors (`CPP-05`). |
| Functions / Closures | **RED** | Secondary base disables virtual dispatch TU-wide (`CPP-11`); `[=]`/`[&]` eagerly captures all locals (`CPP-19`). |
| Aggregates / Memory | **BLACK** | `delete`/`delete[] nullptr` crashes (`CPP-07`); default `operator=` emits raw `memcpy` -> double-free (`CPP-08`); MI layout OOB (`CPP-06`). |
| Errors / Diagnostics | **RED** | Un-evaluable `static_assert` silently passes (`CPP-16`); unknown `<header>` ignored (`CPP-17`). |
| Runtime / IR Lowering | **ORANGE** | Direct netlist IR + builtin STL structs; `<thread>`/`<mutex>`/`<atomic>` are single-threaded stubs (`CPP-20`). |
| Test Coverage | **ORANGE** | Differential harness vs g++/clang++, but only 1 negative test (`private-access`). |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| CPP-01 | **BLACK** | verified | [cpp_parse.c:867](../../../src/frontend/cpp/cpp_parse.c#L867) | `parse_primary` | String literals `>= 192B` silently vanish to `""` (`len=0` for 196B string). | Arena/heap-allocate string literal storage with no silent cap. |
| CPP-02 | **BLACK** | verified | [cpp_lower.c:22064](../../../src/frontend/cpp/cpp_lower.c#L22064) | `lower_stmt` | `switch` omits `break_floors` -> `break;` double-destroys outer locals (`after_sw=1 after_sc=2`). | Record `break_floors[nbreak_stack] = nvars` and guard globals in dtor. |
| CPP-03 | **BLACK** | source | [cpp_lower.c:22227](../../../src/frontend/cpp/cpp_lower.c#L22227) | `lower_stmt` | Early `return`/`break`/`continue`/`goto` from `try` leaves dangling `exc_head` (UAR). | Unlink active `try` frames on every early exit. |
| CPP-04 | **BLACK** | source | [cpp_lower.c:22266](../../../src/frontend/cpp/cpp_lower.c#L22266) | `lower_stmt` | Unmatched catch propagation forgets to copy tag/payload to outer `try` frame. | Copy tag/payload (or store active exception in TLS) before `longjmp`. |
| CPP-05 | **BLACK** | source | [cpp_lower.c:17651](../../../src/frontend/cpp/cpp_lower.c#L17651) | `throw_value` | Destroys outer same-function locals (double-dtor) while skipping intermediate caller dtors. | Per-scope/per-frame unwind cleanup chain. |
| CPP-06 | **BLACK** | source | [cpp_parse.c:8407](../../../src/frontend/cpp/cpp_parse.c#L8407) | `parse_decl_type` | MI `bases[bi].offset` diverges from actual field layout -> OOB writes & aliasing. | Advance `self->size = boff`, place fields at `boff + sub`, advance by `b->size`. |
| CPP-07 | **BLACK** | source | [cpp_lower.c:20331](../../../src/frontend/cpp/cpp_lower.c#L20331) | `lower_expr` | `delete`/`delete[] nullptr` lacks null check (SIGSEGV); `delete[]` runs dtors forward. | Branch over dtor+free when `daddr == 0`; reverse-order array dtors. |
| CPP-08 | **BLACK** | source | [cpp_lower.c:19674](../../../src/frontend/cpp/cpp_lower.c#L19674) | `lower_expr` | Default struct `operator=` emits raw `OP_MEM_BLOCK` (`memcpy`) -> double-free on owning members. | Synthesize memberwise copy/move assignment. |
| CPP-09 | **RED** | verified | [cpp_lex.c:375](../../../src/frontend/cpp/cpp_lex.c#L375) | `pp_parse_arith` | `#if` flattens `+`/`-`/`*`/`/`/`%` and `&&`/`||`/`&`/`|`/`^` to equal precedence. | Standard C/C++ `#if` precedence hierarchy. |
| CPP-10 | **RED** | source | [cpp_lex.c:953](../../../src/frontend/cpp/cpp_lex.c#L953) | `lex_try_expand` | Macro argument splitting ignores string/char quotes (`FOO("a,b")`). | Track quotes and escapes when scanning macro args. |
| CPP-11 | **RED** | source | [cpp_lower.c:14357](../../../src/frontend/cpp/cpp_lower.c#L14357) | `virt_dispatch_ok` | Secondary base disables virtual dispatch TU-wide (static fallback). | Secondary vtables + `this`-adjustment thunks (or fail closed). |
| CPP-12 | **RED** | source | [cpp_parse.c:8393](../../../src/frontend/cpp/cpp_parse.c#L8393) | `parse_decl_type` | `virtual` base inheritance recorded then ignored (diamond duplicates base). | Implement vbptr/vbase offsets or fail closed. |
| CPP-13 | **RED** | verified | [cpp_lower.c:1406](../../../src/frontend/cpp/cpp_lower.c#L1406) | `var_lookup_scoped` | Legacy any-namespace fallback breaks namespace isolation (`Secret::x` visible unqualified). | Remove fallback; resolve via lexical/enclosing/`using`/ADL only. |
| CPP-14 | **RED** | verified | [cpp_lower.c:19683](../../../src/frontend/cpp/cpp_lower.c#L19683) | `lower_expr` | `const` mutation, `= delete`, and `final` derivation unchecked. | Enforce `is_const`, `is_deleted`, and `is_final_spec`. |
| CPP-15 | **RED** | source | [cpp_lower.c:19715](../../../src/frontend/cpp/cpp_lower.c#L19715) | `lower_expr` | Ternary `?:` takes only then-branch type (`c ? 1 : 2.5` truncates to `int`). | Probe both branches and compute C++ common type. |
| CPP-16 | **RED** | source | [cpp_lower.c:22210](../../../src/frontend/cpp/cpp_lower.c#L22210) | `lower_stmt` | Un-evaluable `static_assert` silently passes; `goto` skips destructors. | Diagnose non-const `static_assert`; unwind dtors on `goto`. |
| CPP-17 | **ORANGE** | source | [cpp_lex.c:552](../../../src/frontend/cpp/cpp_lex.c#L552) | `lex_directive` | Unknown `<header>` and `#pragma once` silently ignored. | Fail closed on missing `<header>`; track `#pragma once`. |
| CPP-18 | **ORANGE** | source | [cpp_lower.c:17277](../../../src/frontend/cpp/cpp_lower.c#L17277) | `lower_call` | Overload ties silently broken by declaration order. | Pairwise Pareto comparison + ambiguity diagnostic. |
| CPP-19 | **ORANGE** | source | [cpp_lower.c:17870](../../../src/frontend/cpp/cpp_lower.c#L17870) | `lambda_collect_captures` | `[=]`/`[&]` eagerly captures all in-scope locals (up to 64). | Walk lambda body AST for odr-used variables only. |
| CPP-20 | **GREY** | source | [cpp_prelude.h:563](../../../src/frontend/cpp/cpp_prelude.h#L563) | `cf_prelude_thread` | `<thread>`/`<mutex>`/`<atomic>`/`<condition_variable>` are single-threaded stubs. | See Open Design Decisions. |

## GREY / Open Design Decisions

- Single-threaded `<thread>`/`<mutex>` stubs vs `pthreads`/atomics vs fail-closed (`CPP-20`).
- Compiler-magic builtin STL flags vs self-hosted template containers in `cpp_prelude.h`.
- SJLJ with cleanup chain vs DWARF/Itanium unwinding.
