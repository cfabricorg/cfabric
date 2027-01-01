# `objc` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/objc/` (`abi.h` + 12 `.inc` files, ~2,253 LOC) + wiring in `src/frontend/c/c_synth_expr.inc` & `c_synth_stmt.inc`
- **Tests:** `tests/frontends/objc/test_objc.sh`
- **Overall verdict:** **RED** (with **4 BLACK** silent-corruption/UB findings, **7 RED**, **4 ORANGE**, **1 GREEN** — six sequential token-stream text rewriters cause ARC UAF, raw-C-pointer `objc_retain` crashes, and ivar parameter shadowing)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **ORANGE** | `#import <Foundation/Foundation.h>` bypassed; 6 post-lex token rewriters mutate `g_cf.tokens` without AST. |
| Parsing / AST | **RED** | No ObjC AST; missing categories, extensions, `@class`, protocol properties, general block syntax. |
| Scoping / Names | **BLACK** | `oc_ivar` blindly rewrites matching identifiers without checking params/locals (`OBJC-04`); `oc_captures` ignores brace depth (`OBJC-06`). |
| Types / Checking | **RED** | All object types erase to `void *` (`OBJC-13`); `unsigned char`/`short` encoded as `'I'` (`OBJC-07`); dot-syntax hijacks ANY C pointer (`OBJC-08`). |
| Control Flow | **GREEN** | `@autoreleasepool` (`OBJC-16`) drains cleanly on `return`/`break`/`continue` and fails closed on `goto`. |
| Functions / Closures | **BLACK** | `oc_captures` tags ANY `Ident *` (`FILE *`, `NSRect *`) as `BLOCK_FIELD_IS_OBJECT` -> `objc_retain` crash (`OBJC-03`); hardcodes `void (^)(BOOL)` (`OBJC-05`). |
| Aggregates / Memory | **BLACK** | ARC skips `if (c) x = y;` (`OBJC-01`) and `return (x);` (`OBJC-02`) -> UAF/double-release; MRC `.cxx_destruct` never called (`OBJC-09`). |
| Errors / Diagnostics | **ORANGE** | Most unsupported forms fail closed, but synthetic `__cf_*` tokens leak C errors and protocol conformance isn't checked. |
| Runtime / IR Lowering | **RED** | ~150 `abi.h` instance selectors unreachable (`OBJC-10`); struct sends use `NSInvocation` (`OBJC-11`); non-atomic lazy class registration (`OBJC-12`). |
| Test Coverage | **ORANGE** | 20 happy-path `.m` fixtures including `clang` block interop; lacks ARC control-flow, ivar shadowing, and C-pointer capture tests. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| OBJC-01 | **BLACK** | source | [arc.inc:152](../../../src/frontend/objc/arc.inc#L152) | `objc_expand_arc` | ARC assignment rewrite gated on `stmt`; `if (c) x = y;` skips retain/release -> UAF/double-release. | Lower ARC in C expr/stmt synthesizer on typed lvalues. |
| OBJC-02 | **BLACK** | source | [arc.inc:161](../../../src/frontend/objc/arc.inc#L161) | `objc_expand_arc` | ARC return only matches bare `return ident;`; `return (x);` frees before return (UAF). | Handle ARC return conventions in `synth_stmt` for full expressions & method families. |
| OBJC-03 | **BLACK** | source | [captures.inc:36](../../../src/frontend/objc/captures.inc#L36) | `oc_captures` | Marks EVERY `Ident *` (`FILE *`, `NSRect *`) as `BLOCK_FIELD_IS_OBJECT` -> `objc_retain` crash. | Check C typedef/ObjC class table so only ObjC objects/blocks get object retain. |
| OBJC-04 | **BLACK** | verified | [classes.inc:125](../../../src/frontend/objc/classes.inc#L125) | `oc_ivar` | Blind token ivar rewrite shadows params/locals (`[b echo:42]` returns `0`); misses superclass ivars. | Resolve ivars during C symbol lookup after locals/params. |
| OBJC-05 | **RED** | source | [types.inc:17](../../../src/frontend/objc/types.inc#L17) | `objc_prepare_types` | Hardcodes `void (^)(BOOL)` only; erases generics for 5 hardcoded classes; rewrites uppercase C `.class`. | Parse block declarators in `c_decl.c`; check `objc_class` before `.class`. |
| OBJC-06 | **RED** | source | [captures.inc:98](../../../src/frontend/objc/captures.inc#L98) | `objc_expand_captures` | Blocks only parse after `:` or 1-tok decl; ignores brace depth; no `__block`; direct `__cf_invokeN` call. | Parse `^` blocks in `c_synth_expr.inc` with real capture analysis and `b->invoke`. |
| OBJC-07 | **RED** | source | [classes.inc:89](../../../src/frontend/objc/classes.inc#L89) | `oc_encoding` | `unsigned char`/`short` misencoded as 4-byte `'I'` in `class_addIvar`. | Use `cf_parse_type_name()` and emit full `@encode` strings. |
| OBJC-08 | **RED** | source | [c_synth_expr.inc:1951](../../../src/frontend/c/c_synth_expr.inc#L1951) | `synth_postfix` | Dot-syntax hijacks ANY C pointer `p.length` into `objc_msgSend`. | Track `is_objc_obj` on `CType` and restrict dot-syntax to ObjC objects. |
| OBJC-09 | **RED** | source | [properties.inc:135](../../../src/frontend/objc/properties.inc#L135) | `oc_synthesize` | MRC installs `.cxx_destruct` on runtime class lacking `hasCxxDtor` (never called); ARC skips early `return`. | Emit Mach-O class metadata or chain cleanup on every `dealloc` return path. |
| OBJC-10 | **RED** | source | [abi.h:572](../../../src/frontend/objc/abi.h#L572) | `cf_objc_method` | ~150 AppKit/Metal instance methods have non-NULL `class_name` (unreachable for ObjC instance sends). | Separate `is_class_method` flag instead of overloading `class_name == NULL`. |
| OBJC-11 | **RED** | source | [geometry.inc:20](../../../src/frontend/objc/geometry.inc#L20) | `objc_invoke` | Struct sends use `NSInvocation` runtime bridge; `[super initWithFrame:]` hard-fails. | Lower struct args/returns directly via target `objc_msgSend`/`_stret` ABI. |
| OBJC-12 | **ORANGE** | source | [classes.inc:364](../../../src/frontend/objc/classes.inc#L364) | `objc_expand_classes` | Injects non-atomic `__cf_register_classes()` at every top-level `){`. | Emit `__attribute__((constructor))` / Mach-O `__objc_classlist`. |
| OBJC-13 | **ORANGE** | source | [decl.inc:94](../../../src/frontend/objc/decl.inc#L94) | `objc_interface` | Single global selector table; no categories, extensions, `@class`, or protocol properties. | Per-class selector tables + full interface grammar. |
| OBJC-14 | **ORANGE** | source | [expr.inc:93](../../../src/frontend/objc/expr.inc#L93) | `objc_box` | `@YES`/`@NO` box as `numberWithLong:`; `@-1` and `@("str")` fail. | Preserve `BOOL` for `numberWithBool:`; support unary `-` and `const char *`. |
| OBJC-15 | **ORANGE** | source | [enumeration.inc:3](../../../src/frontend/objc/enumeration.inc#L3) | `objc_expand_enumeration` | Misses pre-declared loop vars and runs after `objc_expand_arc()`. | Parse `for-in` in `c_synth_stmt.inc`. |
| OBJC-16 | **GREEN** | source | [c_synth_stmt.inc:915](../../../src/frontend/c/c_synth_stmt.inc#L915) | `synth_stmt` | `@autoreleasepool` cleanly drains on `return`/`break`/`continue` and rejects `goto`. | Already GREEN. |

## GREY / Open Design Decisions

- Virtual SDK stubs (`cocoa.inc`/`abi.h`) for SDK-less Linux cross-builds vs parsing real macOS SDK headers when present.
- Runtime `objc_allocateClassPair` registration vs emitting real Mach-O `__DATA,__objc_classlist` metadata.
- Replacing the 6 token-rewriter passes with parser-integrated ObjC AST/lowering.
