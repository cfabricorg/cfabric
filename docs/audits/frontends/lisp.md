# `lisp` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/lisp/lisp_frontend.c` (177 LOC), `src/frontend/lisp/lisp_ir.c` (949 LOC), plus coupled `src/runtime/lisp/lisp_core.c` and `lisp_vm.c` (documented here; inline comments placed only inside `src/frontend/lisp/`)
- **Tests:** `tests/frontends/lisp/test_lisp.py`
- **Overall verdict:** **ORANGE** (clean bytecode-to-IR architecture, **0 BLACK**, **7 RED** bugs across reader/compiler/Verilog stack, **8 ORANGE** debts, **1 GREY**)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **RED** | `lisp_read` lacks a trailing delimiter check after digits (`123abc` splits into `123` and `abc`) (`LISP-02`). |
| Parsing / AST | **RED** | `if` and `quote` silently drop extra trailing arguments (`LISP-04`, `LISP-05`); `lisp_compile_body` resets `depth` to `0` (`LISP-10`). |
| Scoping / Names | **RED** | `lisp_free_walk` uses sequential `let*` semantics while `lisp_compile` uses parallel `let`, breaking capturing closures (`LISP-03`). |
| Types / Checking | **RED** | `<` folds left-associatively as binary op: `(< 5 3 2)` returns `1`, `(< 5)` returns `5` (`LISP-01`). |
| Control Flow | **GREEN** | `if` tail-position propagation, forward-only branch check in `lir_depths`, self-tail-call loops, guarded div/mod. |
| Functions / Closures | **ORANGE** | Direct/mutual recursion & closures work, but closures always fall back to `cfrt_lisp_vm_capture` (`LISP-16`). |
| Aggregates / Memory | **ORANGE** | Vectors share a single `heap_used` high-water mark with no per-vector length (`LISP-09`); `(make-vector -1)` exhausts heap (`LISP-08`). |
| Errors / Diagnostics | **ORANGE** | Good form snippets, but empty source says `"outside the bytecode subset"` (`LISP-11`) and VM depth overflow silently returns `0` (`LISP-12`). |
| Runtime / IR Lowering | **RED** | Verilog explicit stack lacks `fp` bounds check (`LISP-07`) and checks `!ret_store[r]` instead of `UINT32_MAX` (`LISP-06`). |
| Test Coverage | **GREEN** | Strong VM oracle parity, RTL, native opt/no-opt, and ELF64 tests. Missing negative tests for LISP-01–05. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| LISP-01 | **RED** | verified | `src/runtime/lisp/lisp_core.c:1065` | `lisp_compile` | `<` folds left-associatively; `(< 5 3 2)` → `1`, `(< 5)` → `5`. | Require exact arity 2 (or true chained pairwise comparison). |
| LISP-02 | **RED** | verified | `src/runtime/lisp/lisp_core.c:193` | `lisp_read` | No delimiter check after digits; `123abc` splits into `123` and `abc`. | Fail with `*ok = 0` unless next char after digits is delimiter/NUL. |
| LISP-03 | **RED** | verified | `src/runtime/lisp/lisp_core.c:839` | `lisp_free_walk` | Uses sequential `let*` scoping vs parallel `let` in `lisp_compile`; valid capturing closures fail. | Walk all `let` init exprs against outer `bound` before adding bound names. |
| LISP-04 | **RED** | verified | `src/runtime/lisp/lisp_core.c:1048` | `lisp_compile` | `(if 1 2 3 4)` silently drops 4th argument. | Check `lisp_cdr(c->heap, rest) == LISP_NIL`. |
| LISP-05 | **RED** | verified | `src/runtime/lisp/lisp_core.c:973` | `lisp_compile` | `(quote 1 2)` silently drops extra arguments. | Check `lisp_cdr(c->heap, args) == LISP_NIL`. |
| LISP-06 | **RED** | source | [lisp_ir.c:668](../../../src/frontend/lisp/lisp_ir.c#L668) | `lir_emit_stack_program` | Checks `if (!ret_store[r]) continue;` instead of `UINT32_MAX` sentinel. | Check `ret_store[r] == UINT32_MAX`. |
| LISP-07 | **RED** | source | [lisp_ir.c:595](../../../src/frontend/lisp/lisp_ir.c#L595) | `lir_emit_stack_program` | No `fp` bounds check against `LIR_STACK_FRAMES` (32) in Verilog explicit stack (two sites). | Guard `new_fp` against `core->local_mem_bytes`. |
| LISP-08 | **ORANGE** | verified | [lisp_ir.c:307](../../../src/frontend/lisp/lisp_ir.c#L307) | `lir_vnew` | Negative `n` wraps unsigned and exhausts 64-word heap. | Treat `n <= 0` as 0-word allocation (or reject). |
| LISP-09 | **ORANGE** | verified | [lisp_ir.c:319](../../../src/frontend/lisp/lisp_ir.c#L319) | `lir_vget` | Bounds check uses global `heap_used`, not per-vector length. | Add per-vector length header and check `index < len`. |
| LISP-10 | **ORANGE** | source | `src/runtime/lisp/lisp_core.c:1094` | `lisp_compile_body` | Resets `depth` to `0`, bypassing `LISP_MAX_DEPTH`. | Thread `depth + 1`. |
| LISP-11 | **ORANGE** | verified | [lisp_frontend.c:114](../../../src/frontend/lisp/lisp_frontend.c#L114) | `compile_source` | Empty source reports `"outside the bytecode subset"`. | Report `"empty program"`. |
| LISP-12 | **ORANGE** | verified | `src/runtime/lisp/lisp_vm.c:90` | `cfrt_lisp_vm` | Depth overflow (`> 8`) silently halts and returns `0`. | Fail loudly or unify depth limit semantics. |
| LISP-13 | **ORANGE** | source | [lisp_ir.c:817](../../../src/frontend/lisp/lisp_ir.c#L817) | `lir_emit_region` | Target-specific `ARCH_WASM` check leaks into frontend IR lowering. | Keep frontend IR target-agnostic. |
| LISP-14 | **ORANGE** | source | [lisp_ir.c:127](../../../src/frontend/lisp/lisp_ir.c#L127) | `lir_recursive` | Missing `callee == NULL` guard before recursion. | Add `if (!callee) return 1;`. |
| LISP-15 | **ORANGE** | source | `src/runtime/lisp/lisp_core.c:1231` | `cfrt_lisp_compile` | Fixed ISA limits give generic `"outside the bytecode subset"` error. | Emit specific limit-exceeded diagnostics. |
| LISP-16 | **GREY** | source | [lisp_ir.c:878](../../../src/frontend/lisp/lisp_ir.c#L878) | `lisp_ir_compile` | Closures unconditionally fall back to `cfrt_lisp_vm_capture`. | See Open Design Decisions. |

## Verified Repro Snippets (RED)

- **LISP-01:** `./cfabric --lang=lisp -e '(< 5 3 2)'` → `1` (exit `0`).
- **LISP-02:** `./cfabric --lang=lisp -e '(define abc 10) (+ 123abc 1)'` → `134` (exit `0`).
- **LISP-03:** `./cfabric --lang=lisp -e '(define f (lambda (x) (lambda (y) (let ((x 10) (z x)) z)))) ((f 3) 0)'` → fails with `"outside the bytecode subset"` (exit `1`).
- **LISP-04 / LISP-05:** `(if 1 2 3 4)` → `2` (exit `0`); `(quote 1 2)` → `1` (exit `0`).

## GREY / Open Design Decisions

- **Closure IR lowering (`LISP-16`):** Keep `cfrt_lisp_vm_capture` fallback or lower flat env records directly to IR?
- **Vector bounds & ISA limits (`LISP-08`, `LISP-09`, `LISP-15`):** Keep headerless 64-word hardware-VM arena or add per-vector length headers?
