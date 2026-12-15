# Frontend tiers and quality gates

CFabric keeps two frontend tiers:

| Tier | Directory | Languages | Contract |
| :--- | :--- | :--- | :--- |
| **First-class** | `src/frontend/` | C, Fab, Vala, V, Typed Forth | Owned, maintained frontend with direct or explicit lowering, tests and documented subset/coverage |
| **Micro** | `src/micro/` | TypeScript, Lisp, Swift (direct IR), plus the legacy `micro_*.c` translators (C lowering) | Experimental documented subsets, native-compiler oracle where available |

The micro tier is **not** limited to C-text translation. `src/micro/micro_common.c`
dispatches direct-to-IR frontends (`src/micro/{lisp,swift,ts}/`) without
generating C, and calls the legacy `micro_*_to_c()` translators only for the
line-oriented languages. The two build selections are separate:

```sh
make                                  # first-class + default micro trio + legacy translators
make FRONTENDS='c fab vala v tforth' MICRO= LEGACY_MICRO=0   # first-class only
make MICRO='lisp swift' LEGACY_MICRO=0                       # C + selected direct-IR micro frontends
make FRONTENDS=vala                   # Vala only (no C-dependent micro languages)
```

`./cfabric --frontends` prints the enabled manifest with `tier` (`frontend` or
`micro`) and lowering kind (`direct-ir`, `c-lowering`, `asm`). Build macros are
`CF_MICRO_TS`, `CF_MICRO_LISP`, `CF_MICRO_SWIFT`, `CF_MICRO_LEGACY`; the older
`CF_FRONTEND_TS/LISP/SWIFT` and `CF_LEGACY_MICRO` names remain aliases.

## Quality levels for micro frontends

- **Q0 / sample**: a small example compiles and runs.
- **Q1 / oracle**: differential/conformance corpus against the native compiler
  where available (`clang`, `swiftc`, `rustc`, `go`, ...), with explicit skip
  reporting when a tool is absent.
- **Q2 / diagnostics and parity**: unsupported syntax is diagnosed with
  source/line information; native and `--verilog` paths agree on checksums.
- **Q3 / complete declared subset**: the documented subset is covered across
  native/RTL and is eligible for promotion to `src/frontend/`.

Promotion to the first-class tier requires a maintained conformance suite and
an explicit coverage decision. Vala and Typed Forth are first-class exceptions
with documented subsets; TypeScript, Lisp and Swift currently sit in the direct
IR micro tier with Q1/Q2 tests and native-compiler or oracle checks.

## Direct-IR micro Q2 evidence

`tests/micro/test_micro_q2.py` (`make test-micro-q2`, also run by `make test`,
`make test-portable`, `make test-par` and the FPGA CI job) is the shared Q2
gate for the direct-IR micro frontends:

| language | diagnostics | oracle | native ↔ RTL parity | Q2 status |
| :--- | :--- | :--- | :--- | :--- |
| Lisp | source/line diagnostics, no stdout on failure | direct IR vs `cfrt_lisp_vm` | shared checksum matches Verilator (`PRINTF`/`RESULT`) | Q2 |
| Swift | source/line diagnostics, no stdout on failure | `swiftc -O` when installed, explicit `SKIP` otherwise | shared checksum matches Verilator (`PRINTF`) | Q2 for the documented S1/S2 subset |
| TypeScript | source/line diagnostics, no stdout on failure | Node/Bun/Deno when available, explicit `SKIP` otherwise | no RTL lowering yet; `--verilog` diagnostic is checked and parity is reported as `SKIP` | Q2 native/diagnostics; RTL gap documented |

The 19 legacy `micro_*.c` translators remain covered separately by
`tests/micro/test_micro_samples.py`, `test_micro_conformance.py` and
`test_micro_java.py`.

## Migrated layout

- `src/micro/lisp/` — `lisp_frontend.c`, `lisp_ir.c` (reader/bytecode compiler
  comes from `src/runtime/lisp/lisp_core.c`); explicit hardware stack and VM
  fallback.
- `src/micro/swift/` — S1/S2 direct-IR Swift frontend and recursive RTL stack.
- `src/micro/ts/` — direct-IR TypeScript frontend, its runtime headers and the
  generated JSON/core prelude inputs (`tools/gen_ts_*.py`).
- `tests/micro/{lisp,swift,ts}/` — the direct-IR micro frontend test
  suites, mirrored alongside `tests/micro/test_micro_*.py` for the
  legacy translators.
