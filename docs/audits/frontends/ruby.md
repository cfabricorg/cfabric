# `ruby` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/ruby/` (6 files, ~1,831 LOC)
- **Tests:** `tests/frontends/ruby/test_ruby.py`
- **Overall verdict:** **ORANGE** (strong static monomorphizing architecture with **0 BLACK**, **3 RED**, **11 ORANGE**, **2 GREEN**)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **ORANGE** | Clean hand-written lexer; missing hex/bin/sci literals, multiline strings, bitwise compound assigns. |
| Parsing / AST | **RED** | Solid Pratt parser, docked for name-matching `puts`/`print` in command-call parsing (`RUBY-02`). |
| Scoping / Names | **ORANGE** | Good block param shadowing; `if`/`while` locals don't persist to enclosing scope (`RUBY-08`); raw pointer ordering (`RUBY-10`). |
| Types / Checking | **RED** | Clean monomorphized types, docked for `a.type != b.type` shortcut returning `false` for distinct hash/array layouts (`RUBY-01`). |
| Control Flow | **ORANGE** | Clean `if`/`elsif`/`unless`/`while`/`until`/ternary/`break`/`next`; dynamic `&&`/`||` rejects non-bool RHS (`RUBY-07`). |
| Functions / Closures | **ORANGE** | Clean specialization; `MAX_ARGS = 4`, no default/splat/keyword args, recursion order restriction (`RUBY-09`). |
| Aggregates / Memory | **ORANGE** | Safe frame-local arena (`RUBY-15`) and bounds checks; no structural array/hash `==` or escaped hash keys (`RUBY-11`). |
| Errors / Diagnostics | **GREEN** | Excellent `cf_micro_diag_error_at` diagnostics with caret formatting and clean runtime trap propagation. |
| Runtime / IR Lowering | **GREEN** | Clean discovery vs emission pass, proper hidden ABI params, overflow-safe range end checks. |
| Test Coverage | **ORANGE** | Good suite + optional MRI oracle; missing tests for `RUBY-01`, `RUBY-02`, `RUBY-03`, `:_a`, `2^53` float eq. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| RUBY-01 | **RED** | verified | [values.inc:178](../../../src/frontend/ruby/values.inc#L178) | `binary` | `a.type != b.type` shortcut runs before `ARRAY`/`HASH` check; `{a: 1} == {a: 1}` returns `false` while `h == h` errors. | Check `ARRAY`/`HASH` kind before type-mismatch shortcut; implement structural `==` or fail closed consistently. |
| RUBY-02 | **RED** | verified | [parse.inc:442](../../../src/frontend/ruby/parse.inc#L442) | `expression` | Name-matches `puts`/`print` for unary command-call args; `show -1` fails. | Decide command-call syntax purely from token/grammar context. |
| RUBY-03 | **RED** | verified | [methods.inc:238](../../../src/frontend/ruby/methods.inc#L238) | `builtin` | Unchecked `OP_ABS` wraps `INT64_MIN` (and `2 ** 63` wraps in `lower.inc:87`). | Trap signed overflow consistently with `divide()` (or use bignums). |
| RUBY-04 | **ORANGE** | verified | [parse.inc:441](../../../src/frontend/ruby/parse.inc#L441) | `expression` | Symbol detection uses `isalpha` only, rejecting `puts :_a`. | Check `== '_' || isalpha(...)`. |
| RUBY-05 | **ORANGE** | verified | [values.inc:167](../../../src/frontend/ruby/values.inc#L167) | `binary` | Lossy `OP_ITOF` comparison: `9007199254740993 == 9007199254740992.0` returns `true`. | Use exact int-vs-double comparison. |
| RUBY-06 | **ORANGE** | verified | [values.inc:62](../../../src/frontend/ruby/values.inc#L62) | `format_number` | Delegates to libc `printf`, emitting `inf`/`1e+15` instead of `Infinity`/`1.0e+15`. | Format special/large floats per Ruby rules. |
| RUBY-07 | **ORANGE** | source | [lower.inc:80](../../../src/frontend/ruby/lower.inc#L80) | `binary_expr` | Dynamic `&&`/`||` rejects non-bool RHS while literal `true && 1` works. | Unify/document operand rules. |
| RUBY-08 | **ORANGE** | source | [lower.inc:128](../../../src/frontend/ruby/lower.inc#L128) | `lower_if` | Restores `l->count` after `if`/`while`, diverging from Ruby method-scoped locals. | Use method-scoped locals or document divergence. |
| RUBY-09 | **ORANGE** | source | [methods.inc:62](../../../src/frontend/ruby/methods.inc#L62) | `invoke` | Recursive method fails if recursive branch precedes base case. | Fixpoint return-type inference across branches. |
| RUBY-10 | **ORANGE** | source | [methods.inc:266](../../../src/frontend/ruby/methods.inc#L266) | `application` | Source-order check compares raw `char *` pointers. | Store explicit declaration sequence index on AST nodes. |
| RUBY-11 | **ORANGE** | source | [values.inc:271](../../../src/frontend/ruby/values.inc#L271) | `field` | Rejects escaped string keys in hash literals. | Unescape keys via `text_literal` logic. |
| RUBY-12 | **ORANGE** | source | [ruby.c:17](../../../src/frontend/ruby/ruby.c#L17) | (limits) | Fixed static limits (`MAX_AST=16384`, `MAX_DEPTH=96`, `MAX_ARGS=4`, etc.). | Grow tables dynamically when needed. |
| RUBY-13 | **ORANGE** | source | [lower.inc:87](../../../src/frontend/ruby/lower.inc#L87) | `binary_expr` | `POW` requires literal nonnegative int exponent and wraps silently. | Support runtime exponents with overflow trap. |
| RUBY-14 | **ORANGE** | source | [values.inc:243](../../../src/frontend/ruby/values.inc#L243) | `array_literal` | Empty arrays default to `ARRAY<INT>`, single-type only. | Acceptable for current static subset. |
| RUBY-15 | **GREEN** | source | [ir.inc:164](../../../src/frontend/ruby/ir.inc#L164) | `allocate` | Frame-local intrusive arena freed on normal and error exit. | Already GREEN. |
| RUBY-16 | **GREEN** | source | [ruby.c:105](../../../src/frontend/ruby/ruby.c#L105) | `ruby_compile_pipeline` | Clean two-pass specialization & hidden ABI lowering. | Already GREEN. |

## Verified Repro Snippets (RED)

- **RUBY-01:** `./cfabric --lang=ruby -e 'puts({a: 1} == {a: 1})'` → `false` (exit `0`).
- **RUBY-02:** `./cfabric --lang=ruby -e 'def show(x); puts x; end; show -1'` → `'show' expects 1 argument` (exit `1`).
- **RUBY-03:** `./cfabric --lang=ruby -e 'a = -9223372036854775807 - 1; puts a.abs; puts 2 ** 63'` → `-9223372036854775808` twice (exit `0`).

## GREY / Open Design Decisions

- **Static subset vs Ruby dynamic scoping/typing (`RUBY-07`, `RUBY-08`).**
- **64-bit integer overflow semantics:** trap all signed overflows or keep wrapping except UB ops (`INT64_MIN / -1`).
