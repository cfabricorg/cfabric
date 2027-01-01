# `cfperl` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/cfperl/` (9 files, ~8,808 LOC)
- **Tests:** `tests/frontends/cfperl/test_cfperl.py`
- **Overall verdict:** **RED** (9 `BLACK`, 7 `RED`, 2 `ORANGE` — severe dual-pipeline semantic drift between `mpl_lower.c` and `mpl_dynamic.inc`, broken `my`/`our`/`local` scoping, flow-insensitive `var->type` SIGSEGV, `[...]` → scalar length, `2^62` wrap)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **ORANGE** | Sigils/POD/`qw` work; `uint64` overflow wraps, `010` decimal, no `1e5`, `"$a[0]"`/`"@a"` broken (`PERL-16`, `PERL-18`). |
| Parsing / AST | **RED** | Bare `{}` blocks fail; `[1,2,3]` parsed as `MPL_E_LIST` (`PERL-06`); `my`/`our`/`local` conflated (`PERL-11`). |
| Scoping / Names | **BLACK** | Direct `my $x` clobbers outer/global `$x` (`PERL-01`); `our $x` collides across packages (`PERL-07`); `my $x = $x + 1` reads `0` (`PERL-08`). |
| Types / Checking | **BLACK** | Direct flow-insensitive `var->type` -> SIGSEGV (`PERL-02`); `>= 2^62` flips negative (`PERL-05`); `ref($queue)` aborts (`PERL-10`). |
| Control Flow | **ORANGE** | Standard loops/branches work; no C-style `for(;;)` or labeled `next`/`last`/`redo`. |
| Functions / Closures | **RED** | Direct subs drop implicit return values (`PERL-12`); no anonymous `sub {}` or closures. |
| Aggregates / Memory | **RED** | `[...]` becomes length (`PERL-06`); `push @a, @b` pushes length; `unshift` evaluates RTL (`PERL-09`); `for` copies instead of aliasing (`PERL-15`); `mpl_concat` static 1024B buffer (`PERL-03`); `take()` arena never frees (`PERL-17`). |
| Errors / Diagnostics | **ORANGE** | Good parser errors, but dynamic path leaks raw C errors for `if (my $x = 1)` / duplicate `while (my $x = ...)` (`PERL-14`). |
| Runtime / IR Lowering | **BLACK** | Dual-pipeline drift (`7/2` = `3` vs `3.5`, `PERL-04`); C signed `%` instead of Perl floored mod (`PERL-13`). |
| Test Coverage | **ORANGE** | Strong happy-path/FFI/retro/grep tests; lacks scoping, parity, large-int, and list-flattening tests. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| PERL-01 | **BLACK** | verified | [mpl_lower.c:285](../../../src/frontend/cfperl/mpl_lower.c#L285) | `mpl_resolve` | Direct path has no block scopes; `my $x` in sub/block overwrites outer/global `$x` (`99 99`). | Separate `mpl_declare_local` from lookup; save/restore `l->nvars` per block. |
| PERL-02 | **BLACK** | source | [mpl_lower.c:260](../../../src/frontend/cfperl/mpl_lower.c#L260) | `mpl_expr_type` | Flow-insensitive `var->type` mutation causes SIGSEGV; user subs returning strings print raw addresses. | Path-sensitive types or fall back to dynamic `V`. |
| PERL-03 | **BLACK** | source | [mpl_lower.c:432](../../../src/frontend/cfperl/mpl_lower.c#L432) | `mpl_concat` | Single 1024B static buffer per AST site truncates & aliases across calls. | Arena/heap-allocate per evaluation. |
| PERL-04 | **BLACK** | verified | [mpl_lower.c:703](../../../src/frontend/cfperl/mpl_lower.c#L703) | `mpl_lower_expr` | Direct `/` lowers to integer `OP_SDIV` (`3`) vs dynamic `double` (`3.5`). | Unify float `/` or require explicit `use integer` + zero guard. |
| PERL-05 | **BLACK** | verified | [mpl_dynamic.inc:666](../../../src/frontend/cfperl/mpl_dynamic.inc#L666) | `mpl_value` | Literals `>= 2^62` silently wrap negative in tagged `V` (`-4611686018427387904`). | Box/promote literals outside signed 63-bit range. |
| PERL-06 | **BLACK** | verified | [mpl_parse.c:629](../../../src/frontend/cfperl/mpl_parse.c#L629) | `mpl_parse_primary` | `[10, 20, 30]` parses as `MPL_E_LIST` and evaluates to scalar `3`. | Implement tagged `MPL_E_ARRAYREF` or reject `[...]` cleanly. |
| PERL-07 | **BLACK** | source | [mpl_dynamic.inc:180](../../../src/frontend/cfperl/mpl_dynamic.inc#L180) | `mpl_name` | Mangling omits `package` name; `our $x` collides across packages in same file. | Include sanitized package name in `our` mangling. |
| PERL-08 | **BLACK** | verified | [mpl_dynamic.inc:1414](../../../src/frontend/cfperl/mpl_dynamic.inc#L1414) | `mpl_statements` | Declares `V v_x={0};` before RHS; `my $x = $x + 1;` reads `0` (`1` instead of `11`). | Evaluate RHS before bringing new lexical into scope. |
| PERL-09 | **BLACK** | verified | [mpl_dynamic.inc:501](../../../src/frontend/cfperl/mpl_dynamic.inc#L501) | `mpl_dynamic_call` | `push @a, @b` pushes length (`1,2`); `unshift` evaluates args RTL. | Flatten array args and evaluate `unshift` args LTR. |
| PERL-10 | **RED** | source | [mpl_values.inc:474](../../../src/frontend/cfperl/mpl_values.inc#L474) | `ref_name` | `ref($queue)` matches `(v & 3) == 2` then aborts in `object()` on `(v & 7) != 2`. | Dispatch `(v & 7) == 6` to `"Thread::Queue"`. |
| PERL-11 | **RED** | source | [mpl_parse.c:844](../../../src/frontend/cfperl/mpl_parse.c#L844) | `mpl_var_list` | `my`/`our`/`local` collapse to `decl_my = 1`; `local` never dynamically binds/restores. | Store distinct decl kind and implement or fail closed. |
| PERL-12 | **RED** | source | [mpl_lower.c:1053](../../../src/frontend/cfperl/mpl_lower.c#L1053) | `mpl_lower_sub` | Direct subs return `0` instead of implicit last-expression value. | Lower trailing `MPL_S_EXPR` as `OP_RET`. |
| PERL-13 | **RED** | source | [mpl_dynamic.inc:743](../../../src/frontend/cfperl/mpl_dynamic.inc#L743) | `mpl_value` | Dynamic `%` uses C signed `%` (`-1 % 3 == -1`) with no zero-divisor guard. | Runtime helper with zero check and Perl floored modulo. |
| PERL-14 | **RED** | source | [mpl_dynamic.inc:1488](../../../src/frontend/cfperl/mpl_dynamic.inc#L1488) | `mpl_statements` | `while (my $x)` leaks to enclosing C scope; `if (my $x)` leaks `undeclared identifier`. | Wrap condition-scoped `my` in `{ ... }` C block. |
| PERL-15 | **RED** | source | [mpl_dynamic.inc:1518](../../../src/frontend/cfperl/mpl_dynamic.inc#L1518) | `mpl_statements` | `for my $x (@a)` copies instead of aliasing; `for (@a)` shadows global `$_`. | Save/restore `v__`; alias loop var or diagnose mutation. |
| PERL-16 | **RED** | source | [mpl_parse.c:349](../../../src/frontend/cfperl/mpl_parse.c#L349) | `mpl_string_expr` | Interpolation skips `$a[0]`, `$h{k}`, `@a`. | Support array/hash interpolation or fail closed. |
| PERL-17 | **ORANGE** | source | [mpl_values.inc:30](../../../src/frontend/cfperl/mpl_values.inc#L30) | `take` | Bump-only TLS arena never reclaims until exit. | Document CLI scope or add reclaimable/loop-scoped arenas. |
| PERL-18 | **ORANGE** | source | [mpl_parse.c:204](../../../src/frontend/cfperl/mpl_parse.c#L204) | `mpl_next` | Numeric overflow wraps `uint64_t`; `010` decimal; no `1e5`; no bare `{}` blocks. | Promote overflow to real, parse octal/`1e5`, parse bare `{}`. |

## GREY / Open Design Decisions

- Unifying hosted compilation onto one pipeline vs maintaining parity across `mpl_lower.c` and `mpl_dynamic.inc`.
- Bump-only arena vs reclaimable heap for long-running loops.
