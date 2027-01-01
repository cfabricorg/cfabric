# `v` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/v/` (34 files, ~40,300 LOC)
- **Tests:** `tests/frontends/v/test_v.py` (143 tests) + `run_upstream.py` (~98.5% upstream macOS ARM64 pass rate)
- **Overall verdict:** **ORANGE** (broad, genuinely engineered direct-IR compiler with **5 BLACK**, **9 RED**, and **6 ORANGE** localized ABI/safety/semantics hazards)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **GREEN** | Clean UTF-8, nested block comments, `#line`, interpolation scanning, fail-closed `cf_die`. |
| Parsing / AST | **ORANGE** | Direct-to-IR via `VLexer` snapshots; fixed static caps (`V-20`). |
| Scoping / Names | **RED** | `function_reference_type` bypasses cross-module `pub` (`V-14`); `load_file` leaks `diagnostic_file` (`V-19`). |
| Types / Checking | **ORANGE** | Strong generics/sum types/optionals/results/narrowing; Vinix `__global` const fold (`V-13`); dup/ranged enum `match` (`V-16`). |
| Control Flow | **RED** | `defer(fn)` runs before inner defers/unlocks (`V-09`); `goto` skips defers/locks (`V-10`); `shared` global nested-lock wrap (`V-11`); busy-poll `select` (`V-18`). |
| Functions / Closures | **BLACK** | Bit-63 closure tagging breaks higher-half/32-bit and jumps to tagged ptr at `MAX_CALL_ARGS` (`V-02`). |
| Aggregates / Memory | **BLACK** | `V_LOCK_BYTES` bakes host `sizeof(pthread_rwlock_t)` (`V-01`); bare `char *` strings truncate NULs (`V-08`); `O(N)` maps (`V-15`). |
| Errors / Diagnostics | **ORANGE** | Clean `cf_die`; failed C struct probe silently falls back (`V-05`). |
| Runtime / IR Lowering | **BLACK** | `asm amd64` drops clobbers (`V-03`); by-value C struct OOB 8B load (`V-04`); `cbridge.c` precedence & `--safe` bypass (`V-06`, `V-07`); unguarded int div-by-zero (`V-12`). |
| Test Coverage | **GREEN** | 143 tests + 2,598 upstream V test harness. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| V-01 | **BLACK** | source | [shared_lowering.inc:3](../../../src/frontend/v/shared_lowering.inc#L3) | `shared_payload` | Bakes host `sizeof(pthread_rwlock_t)` into target IR (Linux 56B -> macOS 200B heap overflow). | Target-aware `pthread_rwlock_t` size table/probe. |
| V-02 | **BLACK** | source | [closure_lowering.inc:6](../../../src/frontend/v/closure_lowering.inc#L6) | `callback_is_closure` | Bit-63 closure tagging fails on higher-half/32-bit and skips check at `MAX_CALL_ARGS`. | Fat `{code, env}` callbacks or trampolines. |
| V-03 | **BLACK** | source | [v.c:18482](../../../src/frontend/v/v.c#L18482) | `asm_statement` | `asm amd64` silently discards all register/memory clobbers in section 3. | Exclude clobbered regs, save/restore callee-saved, emit barrier. |
| V-04 | **BLACK** | source | [v.c:8972](../../../src/frontend/v/v.c#L8972) | `foreign_call` | By-value C struct arg loads full 8B chunks (1–7B OOB read on non-mult-of-8 structs). | Size final chunk load to remaining `record->size - chunk * 8`. |
| V-05 | **BLACK** | source | [v.c:6784](../../../src/frontend/v/v.c#L6784) | `declared_c_record_type` | Failed C record probe silently falls back to V-side layout -> wrong offsets. | Fail closed with `cf_die` in hosted mode. |
| V-06 | **RED** | source | [cbridge.c:927](../../../src/frontend/v/cbridge.c#L927) | `scan_expr` | Textual C macro fallback has no operator precedence and ignores `#if`/`#ifdef`. | Proper C precedence climbing or fail closed on `#if`. |
| V-07 | **RED** | source | [cbridge.c:1099](../../../src/frontend/v/cbridge.c#L1099) | `scan_header_file_depth` | Raw `fopen(path, "rb")` bypasses `--safe` read-path policy. | Route through `cf_safe_fopen(path)`. |
| V-08 | **RED** | source | [v.c:9801](../../../src/frontend/v/v.c#L9801) | `collection_length` | Bare `char *` strings drop sidecar length in aggregates, truncating embedded NULs. | Represent V `string` as `{u8 *str, int len}` descriptor. |
| V-09 | **RED** | verified | [v.c:16073](../../../src/frontend/v/v.c#L16073) | `emit_return` | `defer(fn)` executes before inner block defers/unlocks (prints `fn` then `block`). | Run inner block defers/unlocks before `defer(fn)` in strict LIFO. |
| V-10 | **RED** | source | [v.c:18884](../../../src/frontend/v/v.c#L18884) | `statement` | `goto` jumps directly without unwinding active defers or releasing rwlocks. | Unwind defers/locks to target label depth or reject. |
| V-11 | **RED** | source | [shared_lowering.inc:186](../../../src/frontend/v/shared_lowering.inc#L186) | `lock_block` | `uint16_t locked_local` wraps negative `shared` global IDs -> silent nested-lock deadlock. | Store `int32_t` or `(bool is_global, index)`. |
| V-12 | **RED** | verified | [v.c:3538](../../../src/frontend/v/v.c#L3538) | `int_op` | Integer `/` and `%` omit divide-by-zero guard (`10 / 0` silently prints `0` on ARM64). | Emit `guard_or_panic` divide-by-zero & `INT_MIN / -1` check. |
| V-13 | **RED** | source | [constants.inc:937](../../../src/frontend/v/constants.inc#L937) | `literal_global_fold` | Vinix workaround folds mutable `__global` into compile-time `const`. | Reject mutable `__global` in `const` (or gate behind `--freestanding`). |
| V-14 | **RED** | source | [v.c:8026](../../../src/frontend/v/v.c#L8026) | `function_reference_type` | Skips cross-module `pub` check when taking private function as a value. | Enforce `pub` uniformly on function-value references. |
| V-15 | **ORANGE** | source | [v.c:5075](../../../src/frontend/v/v.c#L5075) | `map_key_index` | Maps use `O(N)` linear array search (`O(N^2)` on large maps). | Back maps with a hash table preserving insertion order. |
| V-16 | **ORANGE** | source | [v.c:17108](../../../src/frontend/v/v.c#L17108) | `match_control` | Misses duplicate cases and enum range coverage bits. | Track duplicates and mark range bits covered. |
| V-17 | **ORANGE** | source | [cbridge.c:621](../../../src/frontend/v/cbridge.c#L621) | `hosted_headers_shadowed` | Detects freestanding SDK solely via `access(pthread.h)`. | Use explicit CLI freestanding mode. |
| V-18 | **ORANGE** | source | [select_lowering.inc:216](../../../src/frontend/v/select_lowering.inc#L216) | `select_statement` | Blocking multi-arm `select` lowers to busy-poll spin loop. | Waiter registration on condvar/futex. |
| V-19 | **ORANGE** | source | [module.c:676](../../../src/frontend/v/module.c#L676) | `load_file` | Overwrites `g_cf.diagnostic_file` without restoring on normal return. | Restore `previous` before returning. |
| V-20 | **ORANGE** | source | [v.c:66](../../../src/frontend/v/v.c#L66) | Fixed caps | Hard static/bitmask caps (`V_MAX_RECORDS=2048`, `V_MAX_SUM_VARIANTS=32`, etc.). | Grow dynamically where feasible. |

## GREY / Open Design Decisions

- Migrating `VT_STRING` from bare `char *` to `{str, len}` (`V-08`).
- Fat `{fn, ctx}` closure ABI vs bit-63 tagging (`V-02`).
- Gating Vinix-specific shims behind `--platform=vinix` / `--freestanding`.
