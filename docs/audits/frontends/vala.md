# `vala` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/vala/` (30 files, ~22,746 LOC)
- **Tests:** `tests/frontends/vala/test_vala.py` (169 tests)
- **Overall verdict:** **ORANGE-RED** (deep GObject/GLib/async/VAPI/ABI engineering, with **3 BLACK**, **8 RED**, **7 ORANGE** findings)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **RED** | `1.to_string()` mis-lexed as `V_REAL` (`VALA-04`); `@keyword` keeps keyword flags (`VALA-05`); `$$` template escape broken (`VALA-06`). |
| Parsing / AST | **ORANGE** | Clean direct token-stream recursive descent; `switch` inserts implicit `break` (`VALA-09`); naive `yield` scan (`VALA-11`); `in` precedence/order (`VALA-07`). |
| Scoping / Names | **GREEN** | Solid nested namespaces, `using`, `global::`, ambiguity checks, access control. |
| Types / Checking | **BLACK** | Nullability completely ignored (`VALA-03`); unsound `Derived[] -> Base[]` covariance (`VALA-10`); narrow generics (`VALA-13`). |
| Control Flow | **ORANGE** | Strong definite-assignment CFG (`assignment.c`), `try`/`catch`/`finally`; `switch` lacks fallthrough diagnostic (`VALA-09`). |
| Functions / Closures | **ORANGE** | Delegates, lambdas, `GTask` `async`/`yield` + liveness spilling (`async_spill.c`); non-atomic POSIX non-ARM64 refcounts (`VALA-12`); abandoned `GTask` leaks (`VALA-16`). |
| Aggregates / Memory | **RED** | Compound custom indexer `a[i] += v` drops operator (`VALA-01`); `lock()` limited to current-class fields (`VALA-08`); Bloom-filter capture over-boxing (`VALA-17`). |
| Errors / Diagnostics | **GREEN** | Clean file/line diagnostics, `GError` domains, unreachable `catch` rejection, `requires`/`ensures`. |
| Runtime / IR Lowering | **ORANGE** | Clean IR lowering + safe-mode guarded `cc`/`libglib`; `template_format` prints `char`/`unichar` as `%d`/`%u` (`VALA-02`); narrow D-Bus/GTK4/VAPI whitelists (`VALA-14`, `VALA-15`, `VALA-18`). |
| Test Coverage | **GREEN** | 169 tests covering POSIX & GObject profiles, `valac` parity, async, generics, VAPI, GIR export, `--checked-views`. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| VALA-01 | **BLACK** | verified | [expr.c:638](../../../src/frontend/vala/expr.c#L638) | `custom_index` | `a[i] += v` drops operator and overwrites with `set(i, v)` (`b[0] == 5` instead of `15`). | Evaluate indices once, `set(i, binary(op, get(i), rhs))`. |
| VALA-02 | **BLACK** | verified | [expr.c:2195](../../../src/frontend/vala/expr.c#L2195) | `template_format` | Formats `char`/`unichar` as `%d`/`%u` (`@"A"` -> `"65"`), rejects objects/structs/enums. | Format via `.to_string()` / `%c` / UTF-8 encode. |
| VALA-03 | **BLACK** | source | [ir.c:24](../../../src/frontend/vala/ir.c#L24) | `vala_types_equal` | Ignores `.nullable`; `null` and `T?` silently assign to non-nullable `T`. | Enforce nullability in `vala_convert`. |
| VALA-04 | **RED** | source | [lexer.c:251](../../../src/frontend/vala/lexer.c#L251) | `lex_tokens` | `1.to_string()` mis-lexed as `V_REAL` because `*s == '.'` omits `isdigit(s[1])`. | Check `*s == '.' && isdigit((unsigned char)s[1])`. |
| VALA-05 | **RED** | source | [lexer.c:240](../../../src/frontend/vala/lexer.c#L240) | `lex_tokens` | `@keyword` strips `@` then still applies `keyword_flags`. | Track `escaped` flag so `@kw` is always a plain identifier. |
| VALA-06 | **RED** | source | [lexer.c:124](../../../src/frontend/vala/lexer.c#L124) | `lex_template` | Lacks `$$` literal escape; `'é'` rejected; `strtoull` ignores `ERANGE`. | Handle `$$`, UTF-8 char literals, and `ERANGE`. |
| VALA-07 | **RED** | source | [expr.c:3100](../../../src/frontend/vala/expr.c#L3100) | `expression` | `in` has precedence 4 and evaluates RHS before LHS. | Give `in` relational precedence and parse left-to-right. |
| VALA-08 | **RED** | source | [parser.c:2287](../../../src/frontend/vala/parser.c#L2287) | `mark_locks` | `lock()` restricted to current-class local fields only. | Resolve lock targets across hierarchies/instances. |
| VALA-09 | **RED** | source | [parser.c:3541](../../../src/frontend/vala/parser.c#L3541) | `switch_statement` | Silently inserts implicit `break` on falling-through `case` arms. | Diagnose missing `break`/`return`/`throw`. |
| VALA-10 | **RED** | source | [ir.c:342](../../../src/frontend/vala/ir.c#L342) | `vala_convert` | Unsound implicit `Derived[] -> Base[]` array covariance. | Require invariant mutable array element types. |
| VALA-11 | **RED** | source | [parser.c:2166](../../../src/frontend/vala/parser.c#L2166) | `declare_main_block` | Raw token scan for `"yield"` misclassifies top-level scripts as `async main`. | Only count top-level `yield` statements/exprs. |
| VALA-12 | **ORANGE** | source | [ir.c:2161](../../../src/frontend/vala/ir.c#L2161) | `change_context_count` | Non-atomic closure/box refcounts on POSIX non-ARM64. | Use `OP_ATOMIC_RMW` on all atomic-capable targets. |
| VALA-13 | **ORANGE** | source | [generics.c:157](../../../src/frontend/vala/generics.c#L157) | `vala_generic_argument_supported` | Rejects `int64`/`uint64`/`float`/`double`/nullable/structs in generics. | Box non-pointer generic args with dup/destroy callbacks. |
| VALA-14 | **ORANGE** | source | [vapi.c:120](../../../src/frontend/vala/vapi.c#L120) | `search_data_dirs` | Hardcodes `vala-0.56/vapi` and `Thread<void*>`. | Discover `vala-*/vapi` dynamically and project `Thread<T>`. |
| VALA-15 | **ORANGE** | source | [dbus.c:69](../../../src/frontend/vala/dbus.c#L69) | `vala_dbus_call` | D-Bus proxy limited to 0-arg sync `void`/`string[]`. | General `GVariant` marshaling + async D-Bus. |
| VALA-16 | **ORANGE** | source | [async.c:258](../../../src/frontend/vala/async.c#L258) | `emit_begin` | Abandoned `GTask` leaks owned inputs and spilled frame locals. | Release all owned frame slots in `async_frame_destroy`. |
| VALA-17 | **ORANGE** | source | [parser.c:2612](../../../src/frontend/vala/parser.c#L2612) | `find_address_taken` | Unscoped fixed hash bitsets over-box on collisions. | Scoped symbol-based capture/address-taken tracking. |
| VALA-18 | **ORANGE** | source | [native_slots.c:338](../../../src/frontend/vala/native_slots.c#L338) | `vala_native_struct_name` | Hardcoded small native-struct/GTK4 whitelists. | Derive C names from VAPI `[CCode (cname = ...)]`. |

## GREY / Open Design Decisions

- Nullability enforcement default (`valac` permissive vs strict non-null, `VALA-03`).
- Hosted-only `cc`/`libglib` probing vs cross-compilation header parser.
- Integrating `--checked-views` into main type checker vs keeping separate experimental subset.
