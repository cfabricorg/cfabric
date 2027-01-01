# Frontend Traffic-Light Audit

Baseline commit: `0bb9f522d` (macOS ARM64).
Scope: All **20 frontends** in `src/frontend/` **except `rust`** (actively developed). `src/micro/` is out of scope.

## Traffic-Light Rubric

| Color | Label | Meaning |
|---|---|---|
| **GREEN** | Solid | Implements the language basic genuinely according to semantics; clean boundaries; fails closed with clear diagnostics; no hidden hacks. |
| **ORANGE** | Acceptable / Debt | Works for normal cases, but has real gaps, fragile coupling, fixed limits, missing edge cases, partial diagnostics, or overly narrow subset that fails cleanly. |
| **RED** | Workaround / Broken | Uses a workaround instead of real semantics (name/string/shape matching, skipping statements, bypassing checks, silently dropping features) **or** miscompiles/crashes on basic constructs. |
| **BLACK** | Severe / Toxic | Worse than Red: silent wrong codegen that looks like it works, use-after-free/UB, unguarded buffer overflow, hardcoded benchmark/test outputs, unguarded host execution outside `--safe`, or impossible entanglement. |
| **GREY** | Undecided | Genuinely ambiguous design trade-off or scope question requiring a product decision. |

Confidence tags: `verified` (confirmed with a `./cfabric` repro probe), `source` (confirmed directly by reading code).

Inline source marker format (comments only, zero behavior changes):

```c
/* AUDIT[<COLOR>] <ID> (<confidence>): <short summary> */
```

Find all critical markers quickly:

```sh
rg 'AUDIT\[(BLACK|RED)\]' src/frontend/
```

---

## Complete Summary Matrix (20 Frontends, Waves 1–4)

| Wave | Frontend | Verdict | BLACK | RED | ORANGE | GREEN | GREY | Top Blockers | Report |
|---|---|---|---:|---:|---:|---:|---:|---|---|
| 1 | **wrenvm** | **GREEN** | 0 | 0 | 5 | 7 | 0 | Minor module-path normalization debt | [wrenvm.md](wrenvm.md) |
| 1 | **ada** | **ORANGE** | 0 | 6 | 5 | 1 | 0 | `-7 mod 3` → `2`, missing return → `0`, erased scalars, `if` as ident | [ada.md](ada.md) |
| 1 | **lisp** | **ORANGE** | 0 | 7 | 8 | 0 | 1 | `(< 5 3 2)` → `1`, `123abc` split, `let` capture mismatch, Verilog `fp` bounds | [lisp.md](lisp.md) |
| 1 | **lua** | **ORANGE** | 0 | 1 | 9 | 4 | 1 | `for i = 1, 5, 0` skips loop; `FLAG_PURE` on mutable table loads | [lua.md](lua.md) |
| 1 | **fab** | **BLACK** | 4 | 10 | 9 | 0 | 1 | Unconditional `restrict` UB, `defer` UAF, `1 ? 2` → `12`, unchecked `stack[256]` | [fab.md](fab.md) |
| 1 | **ruby** | **ORANGE** | 0 | 3 | 11 | 2 | 0 | `{a: 1} == {a: 1}` → `false`, parser name-match `puts`/`print`, `INT64_MIN.abs` wrap | [ruby.md](ruby.md) |
| 2 | **objc** | **RED** | 4 | 7 | 4 | 1 | 0 | ARC `if(c) x=y` & `return (x)` UAF, raw-C-ptr `objc_retain` crash, ivar shadowing | [objc.md](objc.md) |
| 2 | **qasm** | **BLACK** | 4 | 7 | 3 | 1 | 0 | `qasm_fuse_body` >64-gate O(N²) dup, `if` mid-block re-eval, `c[-1]` OOB, stale `consts` | [qasm.md](qasm.md) |
| 2 | **tforth** | **ORANGE** | 1 | 2 | 9 | 3 | 0 | `flow_branch` missing `cf_tf_loans_branch` borrow bypass, `BASE` NULL UB | [tforth.md](tforth.md) |
| 2 | **holyc** | **ORANGE** | 3 | 8 | 7 | 0 | 0 | Mutual macro hang, `$$ = -N` SIGBUS, class-ret NULL SIGSEGV, `--safe` pre-policy `fopen` | [holyc.md](holyc.md) |
| 2 | **assembly** | **ORANGE** | 0 | 1 | 0 | 18 | 0 | x86/x64 `ASM-01`–`ASM-17`, `ASM-19` fixed (`test_assembly_audit.py` 15/15); remaining: `ASM-18` ARM64/RV64 standalone stub | [assembly.md](assembly.md) |
| 2 | **python** | **BLACK** | 5 | 12 | 1 | 0 | 0 | `""`/`[]`/`{}` truthy, untagged value erasure, unchecked stack overflows, cross-class `@property` SIGSEGV, swallowed unmatched `try` | [python.md](python.md) |
| 3 | **chapel** | **BLACK** | 9 | 4 | 2 | 1 | 0 | `max reduce [1,5,3]` → `0`, `otherwise {}` SIGSEGV, `..<` by `s` off-by-one, mutable-bound BCE bypass, 2D slice `writeln`, `ch_strat` ring | [chapel.md](chapel.md) |
| 3 | **cfperl** | **RED** | 9 | 7 | 2 | 0 | 0 | Dual-pipeline drift, `my $x` clobbers global `$x`, flow-insensitive type SIGSEGV, `[...]` → length, `2^62` wrap | [cfperl.md](cfperl.md) |
| 3 | **ts** | **RED** | 5 | 8 | 3 | 1 | 1 | `Number.isInteger(i)` → `false` in versioned loop, Mandelbrot `OP_FTOI`, `f64x2` sum reassociation, `s[-1]` UB | [ts.md](ts.md) |
| 3 | **vala** | **ORANGE-RED** | 3 | 8 | 7 | 0 | 0 | `a[i] += v` drops op, `@"$c"` prints `"65"`, nullability unchecked, `1.to_string()` mis-lexed | [vala.md](vala.md) |
| 4 | **c** | **GREEN** | 0 | 0 | 4 | 13 | 1 | All 4 `BLACK`, 8 `RED`, and `--safe` (`C-17`) fixed (`test_audit_fixes.py` 12/12 + full C/core suites) | [c.md](c.md) |
| 4 | **v** | **ORANGE** | 5 | 9 | 6 | 0 | 0 | Host `sizeof(pthread_rwlock_t)` in IR, bit-63 closure tag, `asm amd64` drops clobbers, OOB C struct load, `cbridge` `--safe` bypass | [v.md](v.md) |
| 4 | **cpp** | **BLACK** | 8 | 8 | 3 | 0 | 1 | `>=192B` strings → `""`, `switch` `break` double-dtor, `try` dangling `exc_head`, MI OOB, `delete[] nullptr` SIGSEGV, shallow `operator=` | [cpp.md](cpp.md) |
| 4 | **swift** | **RED** | 8 | 7 | 3 | 0 | 0 | Static global `[Int]`/`String` clobbered by recursion, unchecked `[Int]` OOB & mutable `let`, `nil!` → `0`, `__cf_swift_retbuf` race | [swift.md](swift.md) |
| **Total** | **20 frontends** | — | **68** | **115** | **101** | **52** | **6** | **342 logged findings (31 Tier-0 fixed)** | — |

---

## Cross-Frontend Systemic Patterns

1. **Silent wrong codegen from speculative / token-level shortcuts:**
   - `c` (`1 ?: *p`, `p ? (int)*p : 0` via `expr_tokens_are_pure`), `ts` (`TS_TYPE_INT` leaking into `Number.isInteger`, unguarded `OP_FTOI` in Mandelbrot SIMD, `f64x2` sum reassociation), `chapel` (mutable-bound BCE & `CHECK_SHAPE` bypass), `objc` (6 sequential token-stream rewriters breaking ARC `if(c) x=y`, `return (x)`, and ivar scoping), `swift` (raw `strstr(source)` injecting Foundation types from comments).
2. **Global static per-site buffers breaking reentrancy/concurrency:**
   - `swift` (`__cf_swift_array_%d`, `__cf_swift_string_%d`, `__cf_swift_retbuf`), `cfperl` (`mpl_concat` 1024B static buffer), `chapel` (`ch_strat` 64-slot ring buffer).
3. **Untagged/erased type representations causing silent corruption:**
   - `python` (untagged 64-bit slots erasing container/attr/param types to `PYV_INT`), `fab` (`:=`, `Result`, `stack`, pipelines hardcoded to `int64_t`), `ada` (all scalars erased to `int64_t`), `cfperl` (flow-insensitive `var->type` SIGSEGV), `c` (`coerce_wire` skipping ptr→narrow-int truncation and struct assign type checks).
4. **Control-flow exits bypassing cleanup / RAII / locks / defers:**
   - `fab` (`defer` before return expr UAF, nested returns skip defers), `cpp` (`switch` `break` double-dtor, `try` early exit dangling `exc_head`, `goto` skips dtors), `c` (`break`/`continue`/`goto` skip `__attribute__((cleanup))`), `v` (`defer(fn)` before inner `defer`/unlock, `goto` leaks rwlocks), `chapel` (`break`/`continue` leak loop-local arrays), `ts` (`finally` non-local exit leaks `try` locals/error), `tforth` (`flow_branch` missing `cf_tf_loans_branch` borrow edge).
5. **`--safe` filesystem policy ordering bugs (TOCTOU / existence oracles / raw `fopen`):**
   - `v` (`cbridge.c` raw `fopen()` bypasses `--safe`), `holyc` (`fopen`/`stat` before policy check), `c` (`include_candidate` `stat()` before policy check + raw `getenv`), `ts` (`ts_source_file` `stat()` before policy check), `chapel` (raw `getenv("CF_CHAPEL_DUMP_C")`).
6. **Healthiest architectural pattern:**
   - Frontends that stay honest about their subset and **fail closed** (`wrenvm`, `lua`, `ruby`, `tforth`, and `v`/`vala` core paths) have dramatically fewer `BLACK` defects than frontends that silently fall through or rewrite raw token streams (`fab`, `python`, `objc`, `cpp`, `assembly`).

---

## Priority Remediation Queue (Highest Leverage First)

1. **Shared infrastructure & primary compiler (`assembly` + `c`):**
   - Fix the 12 `BLACK` x86/x64 encoding & crash bugs in `src/frontend/assembly.c` (`ASM-01`–`ASM-12`) — these affect C inline asm, HolyC, V, and standalone `.s` simultaneously.
   - Fix `C-01`–`C-04` (`?:`, `(int)*p`, ptr→narrow-int truncation, struct assign type check) in `src/frontend/c/`.
2. **One-line / tiny surgical `BLACK` fixes across frontends:**
   - `TFORTH-01` (add `cf_tf_loans_branch` in `flow_branch`), `QASM-01`/`QASM-03`/`QASM-04` (`fb_put`, `ci < 0`, `const`-only cache), `CPP-02`/`CPP-07` (`break_floors` in `switch`, null check in `delete`/`delete[]`), `TS-01`/`TS-05` (`TS_TYPE_INT` in `Number.*`, `s[-1]` guard), `VALA-01`/`VALA-02` (`a[i] += v`, `char` template format), `CHPL-01`/`CHPL-02`/`CHPL-03`/`CHPL-04`/`CHPL-05`/`CHPL-08`/`CHPL-09`, `LUA-07` (`CC_GE`).
3. **`--safe` policy hardening across all frontends:**
   - `V-07`, `HOLYC-07`, `C-17`, `TS-16`, `CHPL-15`.
4. **Structural redesigns (replace workarounds with real semantics):**
   - `fab`: replace token-to-C transpiler with typed AST (`FAB-01`–`FAB-14`).
   - `python`: tagged runtime value representation or fail-closed static typing (`PY-01`–`PY-05`).
   - `objc`: move ARC, ivars, and blocks out of token rewriters into `c_synth_*` (`OBJC-01`–`OBJC-06`).
   - `swift`: replace per-site static `[Int]`/`String` globals & global retbuf with per-activation/heap COW storage (`SWIFT-01`–`SWIFT-08`).
   - `cpp`: heap-backed string literals, proper SJLJ unwind chain, MI layout, memberwise `operator=` (`CPP-01`–`CPP-08`).
   - `cfperl`: unify hosted compilation onto a single pipeline (`PERL-01`–`PERL-09`).
