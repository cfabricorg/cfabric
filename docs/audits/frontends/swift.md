# `swift` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/swift/` (22 files, ~48,626 LOC)
- **Tests:** `tests/frontends/swift/test_swift.py` (426 tests, 17,940 LOC)
- **Overall verdict:** **RED** (broad Swift 6 direct-IR surface & strong diagnostics/test suite, but **8 BLACK** memory-corruption/silent-miscompile bugs, **7 RED**, **3 ORANGE**)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **RED** | `#if` scanner ignores `/* */` (`SWIFT-12`); ident truncation mismatch 63 vs 47 (`SWIFT-13`); raw `strstr(source)` (`SWIFT-11`). |
| Parsing / AST | **ORANGE** | Direct-to-IR via `SwLexer` save/restore; `nest_depth` guarded at 64. |
| Scoping / Names | **RED** | 48+ char idents fail (`SWIFT-13`); `strstr` comment injection (`SWIFT-11`); `let` `[Int]` mutable via subscript (`SWIFT-03`). |
| Types / Checking | **RED** | Force unwrap `!` skips `nil` check (`SWIFT-05`); unchecked 64-bit `Int` ops/div0 (`SWIFT-06`); 1-level class inheritance (`SWIFT-17`); `T? -> U?` leaks on `nil` (`SWIFT-18`). |
| Control Flow | **RED** | Payload-enum `switch` exhaustiveness broken (`SWIFT-08`); `guard` rejects loops/`fatalError` and leaks early refs (`SWIFT-15`). |
| Functions / Closures | **ORANGE** | Escaping closures reject `var`/managed captures (`SWIFT-16`); Darwin-only fn refs (`SWIFT-17`). |
| Aggregates / Memory | **BLACK** | Static global `[Int]`/`String` buffers clobbered by recursion (`SWIFT-01`, `SWIFT-02`); unchecked `[Int]` OOB R/W (`SWIFT-03`, `SWIFT-04`); silent `append`/`remove` loss (`SWIFT-09`); 512-word non-reclaiming bump arena (`SWIFT-10`); Darwin-only/non-atomic ARC (`SWIFT-14`). |
| Errors / Diagnostics | **GREEN** | Binary-searched multi-file `file:line` mapping and typed `do`/`catch`/`throws`. |
| Runtime / IR Lowering | **BLACK** | Global `__cf_swift_retbuf` data race across actors/Tasks (`SWIFT-07`); non-reentrant static buffers (`SWIFT-01`, `SWIFT-02`). |
| Test Coverage | **GREEN** | 426 tests + 82 fixtures covering JIT/AOT parity; lacks recursion/OOB/`nil!`/arena-churn tests. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| SWIFT-01 | **BLACK** | verified | [swift_lower.c:91](../../../src/frontend/swift/swift_lower.c#L91) | `sw_array_alloc_site` | `[Int]` allocates one static global per site; recursion clobbers outer frames (`0` instead of `1`). | Per-activation stack/heap COW buffers. |
| SWIFT-02 | **BLACK** | verified | [swift_aggregates.c:716](../../../src/frontend/swift/swift_aggregates.c#L716) | `sw_string_alloc_site` | `String` allocates one static global per site; recursion overwrites caller (`"XX"` instead of `"AX"`). | Per-invocation heap/COW string buffers. |
| SWIFT-03 | **BLACK** | verified | [swift_aggregates.c:106](../../../src/frontend/swift/swift_aggregates.c#L106) | `sw_array_assign_lvalue` | `[Int]` write omits bounds check & `is_var` check (corrupts `b[0]`; mutates `let` array). | Enforce `sw_mutable_receiver` and unsigned `< count` trap. |
| SWIFT-04 | **BLACK** | source | [swift_expr.c:8291](../../../src/frontend/swift/swift_expr.c#L8291) | `sw_postfix` | `[Int]` subscript read lacks runtime bounds check. | Emit unsigned `index < count` runtime trap. |
| SWIFT-05 | **BLACK** | verified | [swift_expr.c:7915](../../../src/frontend/swift/swift_expr.c#L7915) | `sw_optional_payload` | Force unwrap `!` skips `v.w[0]` `nil` check (`nil!` yields `0`/NULL). | Trap on `v.w[0] == 0` for postfix `!`. |
| SWIFT-06 | **BLACK** | source | [swift_expr.c:10920](../../../src/frontend/swift/swift_expr.c#L10920) | `sw_binary` | 64-bit `Int` `+`/`-`/`*`/`/`/`%` unchecked (wraps & `10 / 0 == 0` on ARM64). | Overflow-checked arithmetic traps & div-by-zero trap. |
| SWIFT-07 | **BLACK** | source | [swift_lower.c:21](../../../src/frontend/swift/swift_lower.c#L21) | `sw_ensure_retbuf` | Global unsynchronized `__cf_swift_retbuf` races across concurrent actors/Tasks. | Caller-stack sret hidden pointer (or TLS). |
| SWIFT-08 | **BLACK** | verified | [swift_stmt.c:1630](../../../src/frontend/swift/swift_stmt.c#L1630) | `sw_lower_switch` | Marks payload enum case `seen` on literal sub-pattern (`case .a(1):`), reading uninit slot (`10`). | Require `sw_pattern_covers_all` on all payload sub-patterns. |
| SWIFT-09 | **RED** | source | [swift_aggregates.c:464](../../../src/frontend/swift/swift_aggregates.c#L464) | `sw_array_append` | `append` drops past 64; `insert`/`removeLast`/`remove(at:)` silently no-op / return `0`. | Dynamic array growth and OOB/empty traps. |
| SWIFT-10 | **RED** | source | [swift_lower.c:73](../../../src/frontend/swift/swift_lower.c#L73) | `sw_alloc_words` | Fixed 512-word global bump arena never frees on `deinit` (SIGTRAP after ~256 allocs). | Native heap `calloc`/`free` on refcount 0 or reclaiming allocator. |
| SWIFT-11 | **RED** | source | [swift.c:11](../../../src/frontend/swift/swift.c#L11) | `sw_foundation_field_types` | Raw `strstr(source)` scans comments/strings to inject Foundation types & toggle UTF-8/ARC modes. | Resolve Foundation types/modes semantically post-lexing. |
| SWIFT-12 | **RED** | source | [swift_lex.c:315](../../../src/frontend/swift/swift_lex.c#L315) | `sw_conditions` | `#if` prescanner ignores `/* ... */` block comments (`/* #if */` fails). | Track nested block comments & multiline strings in `#if` scanner. |
| SWIFT-13 | **RED** | source | [swift_lex.c:555](../../../src/frontend/swift/swift_lex.c#L555) | `sw_next` | Lexer truncates idents at 63 chars vs `SwVar` 47 chars (48+ char idents fail lookup). | Interned/dynamic ident strings or consistent fail-closed cap. |
| SWIFT-14 | **RED** | source | [swift_stmt.c:7](../../../src/frontend/swift/swift_stmt.c#L7) | `sw_ref_lock` | Weak-ref lock hardcodes macOS `os_unfair_lock`; non-weak ARC refcount is non-atomic. | Portable `OP_ATOMIC_*` ARC and side-table weak refs. |
| SWIFT-15 | **RED** | source | [swift_stmt.c:2817](../../../src/frontend/swift/swift_stmt.c#L2817) | `sw_statement_body` | `guard` rejects top-level loops/`fatalError` and leaks earlier `guard let` refs on failure. | Allow loops/Never exits and release already-bound refs on failure. |
| SWIFT-16 | **ORANGE** | source | [swift_defs.c:3470](../../../src/frontend/swift/swift_defs.c#L3470) | `sw_capture_closure` | Escaping closures reject `var`/managed captures; env arena leaks; negated-ptr tagging. | Heap-allocated refcounted capture boxes + fat closure structs. |
| SWIFT-17 | **ORANGE** | source | [swift_defs.c:7565](../../../src/frontend/swift/swift_defs.c#L7565) | `sw_class_def` | Class inheritance capped at 1 level; no `Bool` switch/`fallthrough`; Darwin-only fn refs. | Multi-level vtable inheritance + cross-platform fn refs. |
| SWIFT-18 | **ORANGE** | source | [swift_types.c:1273](../../../src/frontend/swift/swift_types.c#L1273) | `sw_convert` | `T? -> U?` eagerly evaluates inner convert on `nil`, leaking existential arena words. | Branch on `v.w[0]` before inner conversion. |

## GREY / Open Design Decisions

- Splitting native heap/COW storage from bounded Verilog static arenas (`SWIFT-01`, `SWIFT-02`, `SWIFT-10`).
- Keeping direct-to-IR `SwSave` re-lexing vs introducing a lightweight AST.
- Packed UTF-8 + grapheme-cluster `Character` vs 1-byte-per-word strings.
