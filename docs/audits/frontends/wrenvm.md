# `wrenvm` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/wrenvm/wrenvm.c` (266 LOC), wired via `src/frontend/frontend.c` and `src/main.c:7010`
- **Tests:** `tests/frontends/wren/test_wrenvm.py`
- **Overall verdict:** **GREEN** (clean wrapper over pinned upstream Wren 0.4.0 with minor ORANGE module-path debt; no RED or BLACK issues)

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | N/A | Delegated to upstream Wren 0.4.0 (`third_party/wren/`). |
| Parsing / AST | N/A | Delegated to upstream Wren 0.4.0. |
| Scoping / Names | **ORANGE** | Lexical scoping delegated; wrapper doesn't canonicalize `.wren` suffix or entry-path `..` segments consistently. |
| Types / Checking | N/A | Dynamic language; delegated to upstream Wren 0.4.0. |
| Control Flow | N/A | Delegated to upstream Wren 0.4.0 (including fibers). |
| Functions / Closures | N/A | Delegated to upstream Wren 0.4.0. |
| Aggregates / Memory | **GREEN** | `malloc`/`free` paired cleanly and matches Wren `resolveModuleFn` ownership contract (`third_party/wren/src/vm/wren_vm.c:736-740`). |
| Errors / Diagnostics | **GREEN** | `wrenvm_error` matches upstream Wren format; returns `0`/`65`/`70`; unsupported flags fail closed in `main.c:7010-7019`. |
| Runtime / IR Lowering | N/A | Intentionally runs directly on upstream Wren VM (no CFabric IR). |
| Test Coverage | **GREEN** | Covers core language, closures, fibers, GC stress, imports, error exit codes, unsupported flags. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function / Area | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| WRENVM-01 | **GREEN** | source | [wrenvm.c:19](../../../src/frontend/wrenvm/wrenvm.c#L19) | `wrenvm_write` | Cleanly forwards VM output to `stdout`. | Already GREEN. |
| WRENVM-02 | **GREEN** | source | [wrenvm.c:24](../../../src/frontend/wrenvm/wrenvm.c#L24) | `wrenvm_error` | Matches upstream Wren compile/runtime/stack-trace stderr format. | Already GREEN. |
| WRENVM-03 | **GREEN** | source | [wrenvm.c:48](../../../src/frontend/wrenvm/wrenvm.c#L48) | `wrenvm_is_builtin_module` | Preserves `"random"` / `"meta"` names per `resolveModuleFn` contract. | Already GREEN. |
| WRENVM-04 | **GREEN** | source | [wrenvm.c:55](../../../src/frontend/wrenvm/wrenvm.c#L55) | `wrenvm_normalize_path` | Handles abs/rel/`.`/`..`/leading `..`/empty paths safely. | Already GREEN. |
| WRENVM-05 | **ORANGE** | source | [wrenvm.c:106](../../../src/frontend/wrenvm/wrenvm.c#L106) | `wrenvm_join_module` | Dead local variable `ilen` (also unused `#include <errno.h>`). | Remove unused `ilen` and `<errno.h>`. |
| WRENVM-06 | **ORANGE** | source | [wrenvm.c:126](../../../src/frontend/wrenvm/wrenvm.c#L126) | `wrenvm_relative_module_path` | Checks `path[0] == '.'` instead of `./` or `../`, mishandling `.hidden` / `..foo`. | Share helper checking `./` or `../` consistently across all three path functions. |
| WRENVM-07 | **ORANGE** | source | [wrenvm.c:139](../../../src/frontend/wrenvm/wrenvm.c#L139) | `wrenvm_resolve_module` | Does not strip `.wren` suffix (unlike `wrenvm_module_name`); `./util` and `./util.wren` load twice. | Canonicalize `.wren` suffix consistently (or document raw spelling if required by upstream suite). |
| WRENVM-08 | **GREEN** | source | [wrenvm.c:160](../../../src/frontend/wrenvm/wrenvm.c#L160) | `wrenvm_read_file` | Safe-checks `cf_safe_check_read` + `cf_safe_fopen`, validates `fseek`/`ftell`/`fread`. | Already GREEN. |
| WRENVM-09 | **GREEN** | source | [wrenvm.c:190](../../../src/frontend/wrenvm/wrenvm.c#L190) | `wrenvm_load_module` | Appends `.wren` when absent; returns zeroed result on failure. | Already GREEN. |
| WRENVM-10 | **ORANGE** | source | [wrenvm.c:211](../../../src/frontend/wrenvm/wrenvm.c#L211) | `wrenvm_module_name` | Strips `.wren` and prepends `./`, but does not call `wrenvm_normalize_path`. | Normalize stripped entry path via `wrenvm_normalize_path`. |
| WRENVM-11 | **ORANGE** | source | [wrenvm.c:248](../../../src/frontend/wrenvm/wrenvm.c#L248) | `cf_wrenvm_run` | Mutates process-global `cfGcStressEnabled` via inline `extern`. | Store GC-stress flag on `WrenVM` and declare in a header. |
| WRENVM-12 | **GREEN** | source | [main.c:7010](../../../src/main.c#L7010) | `main` (`CF_LANG_WRENVM`) | Rejects `-e`, `-o`, `-c`, `--verilog`, cross-target, and `--safe` cleanly. | Already GREEN. |

## GREY / Open Design Decisions

- **`.wren` suffix canonicalization (`WRENVM-07`):** Decide whether `wrenvm_resolve_module` should strip `.wren` to prevent double-loading `./util` vs `./util.wren` or preserve exact upstream CLI compatibility.
