# `python` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/python/` (5 files, ~5,866 LOC)
- **Tests:** `tests/frontends/python/`
- **Overall verdict:** **BLACK** (5 `BLACK`, 12 `RED`, 1 `ORANGE` — untagged 64-bit value erasure, truthiness of `""`/`[]`/`{}`, unchecked stack overflows, cross-class `@property` SIGSEGV, swallowed unmatched exceptions)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **RED** | `r""`/`b""`/`u""`/`rf""` prefixes are dead code (`PY-07`); `decode_string` strips `\` from unknown escapes (`PY-08`). |
| Parsing / AST | **RED** | Tuples conflated with lists; `await`/`async` stripped (`PY-14`); chained comparisons duplicate RHS AST (`PY-16`); `py_program_free` leaks (`PY-18`). |
| Scoping / Names | **RED** | `global`/`nonlocal` are no-ops (`PY-10`); `x += 1` only searches locals; nested `for a, b` clobber `__cf_unpack_tmp`. |
| Types / Checking | **BLACK** | Untagged 64-bit slots erase container/attr/param/return types to `PYV_INT` (`PY-02`); brittle AST heuristics (`PY-12`). |
| Control Flow | **BLACK** | `""`/`[]`/`{}` are truthy (`PY-01`); negative-step `range()` broken (`PY-06`); unmatched `try` exceptions swallowed (`PY-05`); `exc_handlers[16]`/`loops[32]` overflow unchecked (`PY-03`). |
| Functions / Closures | **RED** | `call_closure` ignores defaults/kwargs and truncates >7 args (`PY-13`); `stmt_returns_closure` misclassifies (`PY-12`). |
| Aggregates / Memory | **BLACK** | Global name-only `@property`/`@staticmethod` dispatch causes cross-class SIGSEGV (`PY-04`); container indexing erases types (`PY-02`). |
| Errors / Diagnostics | **RED** | Unmatched exceptions swallowed (`PY-05`); `except E as e` dropped; `assert` calls `exit(1)` (uncatchable). |
| Runtime / IR Lowering | **ORANGE** | Bigint fast/slow path, DFA regex, and native ABI checks are solid; `asyncio`/`argparse` are no-op stubs; float `//`/`%` wrong (`PY-11`). |
| Test Coverage | **ORANGE** | Strong bigint/regex/http/security tests; skips AOT `-o` on 10 suites and misses truthiness/scoping/exception edge cases. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| PY-01 | **BLACK** | verified | [py_lower.c:1350](../../../src/frontend/python/py_lower.c#L1350) | `lower_bool_expr` | Returns const `1` for every `PYV_STR`; passes raw heap ptrs for `list`/`dict` (`bool("")==True`, `not []==False`). | Check `len != 0` / `__bool__` in one shared `truthiness()` helper. |
| PY-02 | **BLACK** | verified | [py_lower.c:1957](../../../src/frontend/python/py_lower.c#L1957) | `lower_expr` | Untagged 64-bit slots erase container/attr/param/return types to `PYV_INT`, printing heap pointers/float bits as ints. | Tagged runtime value representation or fail-closed static typing. |
| PY-03 | **BLACK** | source | [py_lower.c:3267](../../../src/frontend/python/py_lower.c#L3267) | `lower_stmt` | Unchecked stack array overflows on `exc_handlers[16]`, `loops[32]`, `locals[256]`, `g_cf.core_count`. | Bounds-check every push (or grow dynamically) with diagnostic. |
| PY-04 | **BLACK** | source | [py_lower.c:2054](../../../src/frontend/python/py_lower.c#L2054) | `lower_expr` | Global name-only `@property`/`@staticmethod` dispatch jumps to raw field value across unrelated classes (SIGSEGV). | Dispatch descriptors on receiver's runtime class object. |
| PY-05 | **BLACK** | verified | [py_lower.c:3274](../../../src/frontend/python/py_lower.c#L3274) | `lower_stmt` | Unmatched `try`/`except` exceptions fall through and are silently swallowed; `try...else` spliced into `try`; `except E as e` dropped. | Re-propagate unmatched exceptions after `finally`; bind alias `e`; run `else` outside handler. |
| PY-06 | **RED** | verified | [py_lower.c:3356](../../../src/frontend/python/py_lower.c#L3356) | `lower_stmt` | `range()` hardcodes `LT`; negative step never executes, `step == 0` loops forever. | Raise `ValueError` on `step == 0`; pick `<` vs `>` from step sign. |
| PY-07 | **RED** | source | [py_lexer.c:184](../../../src/frontend/python/py_lexer.c#L184) | `py_lex` | `isalpha` shadows prefixed strings; `r""`/`b""`/`u""`/`rf""` are dead code (syntax error). | Move unified prefixed-string check above identifier lexing. |
| PY-08 | **RED** | verified | [py_lexer.c:86](../../../src/frontend/python/py_lexer.c#L86) | `decode_string` | Strips `\` from unknown escapes (`"\d"` → `"d"`), breaking regexes and `\x`/`\u`. | Preserve `\` on unknown escapes; implement `\x`/`\u`/`\U`. |
| PY-09 | **RED** | source | [py_lower.c:1849](../../../src/frontend/python/py_lower.c#L1849) | `lower_expr` | F-string only does `find_local`; drops expressions/globals/escapes and prints float bits as ints. | Parse `{expr}` with real expression parser and format by type. |
| PY-10 | **RED** | verified | [py_lower.c:3049](../../../src/frontend/python/py_lower.c#L3049) | `lower_stmt` | `global`/`nonlocal` are no-ops; writing a `global` creates a local; `+=` misses globals. | Track `global`/`nonlocal` in scope analysis and route to global slots. |
| PY-11 | **RED** | verified | [py_lower.c:2122](../../../src/frontend/python/py_lower.c#L2122) | `lower_expr` | Float `//` emits `OP_FDIV` (`7.0 // 2.0 == 3.5`), float `%` uses C `fmod` (`-7.0 % 3.0 == -1.0`). | Emit `OP_FFLOOR(OP_FDIV)` and Python floor-modulo. |
| PY-12 | **RED** | source | [py_lower.c:1781](../../../src/frontend/python/py_lower.c#L1781) | `stmt_returns_closure` | Brittle AST shape heuristics misclassify return/param types. | Replace with proper type inference or runtime value tags. |
| PY-13 | **RED** | source | [py_lower.c:1796](../../../src/frontend/python/py_lower.c#L1796) | `call_closure` | Ignores default args/kwargs and silently truncates >7 args. | Track arity/defaults on closure descriptor; reject excess args. |
| PY-14 | **RED** | source | [py_parse.c:365](../../../src/frontend/python/py_parse.c#L365) | `parse_unary` | Silently strips `await`; `async`/`asyncio`/`argparse` are no-op stubs. | Wire to real `cfrt_async_*` or fail closed. |
| PY-15 | **RED** | source | [py_lower.c:3090](../../../src/frontend/python/py_lower.c#L3090) | `lower_stmt` | `a, b = pair` sets `a = pair`, `b = 0`; excess RHS dropped; nested `for a, b` clobber `__cf_unpack_tmp`. | Unpack single-RHS sequences with length check; unique temp per loop. |
| PY-16 | **RED** | source | [py_parse.c:499](../../../src/frontend/python/py_parse.c#L499) | `parse_cmp` | Reuses `prev_rhs` AST node, evaluating chained comparison operand twice. | Evaluate each intermediate operand once into a temp slot. |
| PY-17 | **RED** | source | [py_lower.c:3216](../../../src/frontend/python/py_lower.c#L3216) | `lower_stmt` | `with` calls 1-arg `__exit__(self)` and skips `__exit__`/`fclose` on exceptions. | Wrap body in exception handler calling 4-arg `__exit__`. |
| PY-18 | **ORANGE** | source | [py_parse.c:1191](../../../src/frontend/python/py_parse.c#L1191) | `py_program_free` | Leaks all AST/module memory; silent caps (>64 mods, >128 globals, 4095B `read()`). | Free AST/use arena; diagnose or grow caps dynamically. |

## GREY / Open Design Decisions

- **Dynamic tagged `PyVal` vs fail-closed statically-typed Python subset (`PY-02`, `PY-12`).**
- **Real `cfrt_async_*` / `cfrt_exc_*` wiring vs fail-closed rejection (`PY-14`, `PY-05`).**
- **Distinct immutable `tuple` type vs list alias.**
