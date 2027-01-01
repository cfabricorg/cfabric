# `qasm` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/qasm/qasm.c` (2,674 LOC)
- **Tests:** `tests/frontends/qasm/test_qasm.py`
- **Overall verdict:** **BLACK** (solid oracle-verified gate core, overshadowed by **4 BLACK** bugs: `qasm_fuse_body` O(N²) tail duplication >64 gates, `if` re-evaluating condition mid-block, `c[-1]` OOB stack write, stale `p->consts` after var mutation; plus **7 RED**, **3 ORANGE**, **1 GREEN**)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **ORANGE** | Accepts malformed numbers (`1.2.3`, `1e`) verbatim into C; lacks QASM 3 bases/underscores (`QASM-13`). |
| Parsing / AST | **ORANGE** | Single-pass token parser; multiline/commented `include` silently skipped (`QASM-09`). |
| Scoping / Names | **RED** | Flat global tables; no block scoping (`QASM-10`); duplicate `qreg`/`creg` unchecked (`QASM-08`); outer var shadows `for` var in angles (`QASM-07`). |
| Types / Checking | **RED** | `bool b = true;` fails (`QASM-07`); mutable vars stay cached in `p->consts` (`QASM-04`); `float %= 2` leaks raw C error. |
| Control Flow | **BLACK** | `if (cond) { ... }` re-evaluates `cond` per statement (`QASM-02`); `return;` falls through (`QASM-05`); no `else` (`QASM-10`). |
| Functions / Closures | **ORANGE** | `gate`/`def` inlining and aliasing checks are solid (`QASM-15`), but `def` cannot contain control flow/`measure`/locals and `return;` doesn't exit. |
| Aggregates / Memory | **BLACK** | `measure q[0] -> c[-1];` omits `ci < 0` -> OOB stack write (`QASM-03`); unchecked `malloc` in multi-shot (`QASM-12`). |
| Errors / Diagnostics | **RED** | Non-NUL-terminated `p->src + nm->off` passed to `%s` in `qdie` (`QASM-08`); `qx_expand` destroys file/line map (`QASM-09`). |
| Runtime / IR Lowering | **BLACK** | `qasm_fuse_body` calls `fb_puts(&out, line)` >64 gates, duplicating entire rest of C program (`QASM-01`); shift UB in compiler (`QASM-11`). |
| Test Coverage | **ORANGE** | Strong 10-circuit `itsubaki/qasm` oracle & multi-backend tests; misses >64-gate fusion, self-mutating `if`, negative `creg`, mutated var index. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| QASM-01 | **BLACK** | source | [qasm.c:2393](../../../src/frontend/qasm/qasm.c#L2393) | `qasm_fuse_body` | Inactive `pend` slots never reused; past 64 gates calls `fb_puts(&out, line)` on non-NUL slice -> O(N²) program duplication. | Reuse inactive slots and always emit with `fb_put(&out, line, llen)`. |
| QASM-02 | **BLACK** | verified | [qasm.c:1984](../../../src/frontend/qasm/qasm.c#L1984) | `qcond_stmt` | Prepends `if (cond)` to every statement instead of a C block; mutating `cond` mid-block silently skips remaining statements (`c=01` vs `11`). | Emit real C `if (cond) { ... }` blocks. |
| QASM-03 | **BLACK** | source | [qasm.c:1446](../../../src/frontend/qasm/qasm.c#L1446) | `qparse_measure_stmt` | Checks `ci >= cr->size` but omits `ci < 0`; `c[-1]` writes out of bounds on stack. | Check `ci < 0 || ci >= cr->size`. |
| QASM-04 | **BLACK** | verified | [qasm.c:1891](../../../src/frontend/qasm/qasm.c#L1891) | `qparse_var_decl_stmt` | Caches mutable var in `p->consts` and never invalidates on assignment (`k=0; k=1; x q[k]` hits `q[0]`). | Only cache immutable `const` bindings in `p->consts`. |
| QASM-05 | **RED** | verified | [qasm.c:1363](../../../src/frontend/qasm/qasm.c#L1363) | `qemit_body` | `return;` in `def` executes `continue;` instead of `break;`, falling through to remaining gates. | `break` on `return;` in `def` and emit C `return` for conditional/top-level. |
| QASM-06 | **RED** | source | [qasm.c:1744](../../../src/frontend/qasm/qasm.c#L1744) | `qc_prim` | Condition parser omits `c[i]`, `const` lookup, arithmetic, and unary `-`. | Unify classical expression parsing across conditions and initializers. |
| QASM-07 | **RED** | source | [qasm.c:447](../../../src/frontend/qasm/qasm.c#L447) | `qexpr_atom` | Omits `true`/`false`/shifts/`%`; outer var shadows `for` loop var in gate angles. | Unified lexical scope stack + full QASM 3 expression ops. |
| QASM-08 | **RED** | source | [qasm.c:754](../../../src/frontend/qasm/qasm.c#L754) | `qdeclare_reg` | No duplicate register check; passes non-NUL-terminated `p->src + nm->off` to `%s` in `qdie`. | Reject duplicates cleanly; use `%.*s` in `qdie`. |
| QASM-09 | **RED** | source | [qasm.c:2056](../../../src/frontend/qasm/qasm.c#L2056) | `qparse_stmt` | Multiline/commented `include` silently dropped; `qx_expand` loses file/line map. | Handle `include` in tokenized parser with line/file tracking. |
| QASM-10 | **RED** | source | [qasm.c:2007](../../../src/frontend/qasm/qasm.c#L2007) | `qparse_stmt_cond` | No `else`, no `for` in `if`, flat global `p->vars` fails on `for` iteration 2. | Add lexical block scopes, `else`, and full stmt grammar in `def`. |
| QASM-11 | **RED** | source | [qasm.c:706](../../../src/frontend/qasm/qasm.c#L706) | `qeval_shift` | Unchecked shift count UB in compiler (`1 << 70`). | Validate `0 <= shift < 63` before shifting. |
| QASM-12 | **ORANGE** | source | [qasm.c:2583](../../../src/frontend/qasm/qasm.c#L2583) | `qasm_translate` | Unchecked `malloc` and `tmp[2048]` `qout` line cap in multi-shot mode. | Check `malloc`; use `qappend` instead of `qout`. |
| QASM-13 | **ORANGE** | source | [qasm.c:264](../../../src/frontend/qasm/qasm.c#L264) | `qlex` | Accepts malformed numbers (`1.2.3`, `1e`); lacks QASM 3 bases/underscores/`\"`. | Validate numeric syntax and support QASM 3 literals. |
| QASM-14 | **ORANGE** | source | [qasm.c:1033](../../../src/frontend/qasm/qasm.c#L1033) | `qemit_builtin_stab` | Stabilizer rejects uncontrolled `gphase` and Clifford `negctrl @ x`. | Treat uncontrolled `gphase` as no-op and lower `negctrl @ {x,y,z}` via `X`. |
| QASM-15 | **GREEN** | source | [qasm.c:1228](../../../src/frontend/qasm/qasm.c#L1228) | `qemit_call` | Clean broadcasting, distinct-qubit aliasing checks, arity & recursion guard (`depth > 40`). | Already GREEN. |

## GREY / Open Design Decisions

- Structured gate buffer vs text-level C fusion in `qasm_fuse_body`.
- Compile-time unrolled `for` vs runtime dynamic qubit indexing `q[k]` boundary.
