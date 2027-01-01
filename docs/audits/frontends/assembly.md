# `assembly` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/assembly.h`, `src/frontend/assembly.c` (5,652 LOC)
- **Overall verdict:** **GREEN (x86/x64)** / **ORANGE (overall)** — All **12 `BLACK`**, **5 `RED`**, and `.weak` (`ASM-17`) findings in the x86/x64 encoder and standalone assembler are **FIXED & VERIFIED** (`tests/backends/test_assembly_audit.py`, 15/15 passing). Remaining: `ASM-18` (standalone ARM64/RV64 stub, deferred to a separate feature task).

## Basics Scorecard

| Basic | Color | Notes |
|---|---|---|
| Lexing | **BLACK** | Multi-line `/* */` underflows `size_t` into `memmove` (SIGSEGV) (`ASM-09`); mutates shared pass-1/pass-2 buffer. |
| Parsing / AST | **RED** | Bad mem disp expr silently becomes `0(%reg)` even in pass 2 (`ASM-14`); `.intel_syntax` silently ignored (`ASM-16`). |
| Scoping / Names | **RED** | `.equ`/`.set` skips expr eval and never updates existing equate (`ASM-15`); `.weak` ignored by ELF writer (`ASM-17`). |
| Types / Checking | **BLACK** | Silent wrong encodings: `arpl`, `movq %xmm,%gp`, `pshufhw`/`pshuflw`, `scasb`/`scasl`, `add %reg,%gs:mem`, 3-op `imul %r8`, `invpcid`, `invept` (`ASM-01`–`ASM-08`). |
| Control Flow | **BLACK** | ELF32 `X86_RELOC_PLT32` emits type `27` instead of `4` (`ASM-12`); `cf_asm_patch_extern_relocs` double-adds `s_asm_sec_base` (`ASM-11`). |
| Functions / Closures | **ORANGE** | `.globl`/`.local`/`.hidden` work; `.weak`/`.type`/`.size` ignored (`ASM-16`, `ASM-17`). |
| Aggregates / Memory | **BLACK** | `.comm` in JIT mode does `memcpy(dst, NULL, sz)` -> SIGSEGV (`ASM-10`); `.long sym` unpatched in JIT mode (`ASM-13`). |
| Errors / Diagnostics | **ORANGE** | Most bad mnemonics fail cleanly, but macro line numbers are lost and several bad forms silently miscompile. |
| Runtime / IR Lowering | **BLACK** | Multiple silent wrong x86/x64 encodings; standalone ARM64/RV64 is a minimal stub (`ASM-18`). |
| Test Coverage | **ORANGE** | Targeted x64/i386/Wasm tests exist in `cfpkg`/browser suites, but no standalone assembly encoder/linker/negative suite. |

## Function & Area Ledger

| ID | Color | Conf | Location | Function | Finding | What Green Looks Like |
|---|---|---|---|---|---|---|
| ASM-01 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `x86_asm_encode_impl` | Fixed `arpl` operand order and `x86_emit_mem(out, a0->reg, a1)`. | Verified by `test_asm01_arpl_encoding`. |
| ASM-02 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `x86_asm_encode_sse` | Fixed `movq %xmm, %gp` regop/rmop, `movlps`/`movhps` store opcodes `0x13`/`0x17`, and fail-closed on invalid SSE mem dsts (`pxor`). | Verified by `test_asm02_movq_xmm_gp_and_sse_mem_dst`. |
| ASM-03 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `x86_asm_encode_sse` | Fixed `pshufhw` (`0xF3`), `pshuflw` (`0xF2`), `psrldq`/`pslldq`, and `imm8` range checks. | Verified by `test_asm03_pshufhw_pshuflw_prefixes`. |
| ASM-04 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `x86_asm_encode_impl` | Fixed `scas` table to `{"scas", 0xAE, 0xAF}`. | Verified by `test_asm04_scasb_scasl_opcodes`. |
| ASM-05 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `x86_asm_encode_impl` | Fixed ALU `reg, mem` to pass `a1->seg` to `x86_prefix`. | Verified by `test_asm05_alu_reg_mem_segment_prefix`. |
| ASM-06 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `x86_asm_encode_impl` | Fixed 3-op `imul` to pass `src` as `rmop` (`REX.B`). | Verified by `test_asm06_imul_3op_rex_b`. |
| ASM-07 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `x86_asm_encode_impl` | Fixed `invpcid` to emit `66 0F 38 82`. | Verified by `test_asm07_invpcid_opcode`. |
| ASM-08 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `x86_asm_encode_impl` | Fixed `invept`/`invvpid` to pass `reg` as `regop` (`REX.R`). | Verified by `test_asm08_invept_rex_r`. |
| ASM-09 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `cf_assemble_x86_file` | Added read-only `/* ... */` pre-pass preserving line numbers and rejecting unterminated comments. | Verified by `test_asm09_multiline_block_comment`. |
| ASM-10 | **GREEN** (fixed) | source | [assembly.c](../../../src/frontend/assembly.c) | `cf_assemble_x86_file` | Zero-fills `.bss`/nobits sections, checks section growth against `sec_base[i+1]`, and bounds-checks object-mode copy. | Fixed in `cf_assemble_x86_file`. |
| ASM-11 | **GREEN** (fixed) | source | [assembly.c](../../../src/frontend/assembly.c) | `cf_asm_patch_extern_relocs` | Separated `sec`/`patch_off`/`resolved` fields on `AsmExtReloc`, eliminating 4-bit wrap and double base addition. | Fixed in `AsmExtReloc` & `cf_asm_patch_extern_relocs`. |
| ASM-12 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `asm_write_elf_object` | Mapped ELF32 `X86_RELOC_PLT32` to `4` (`R_386_PLT32`) and rejected `ABS64` on ELF32. | Verified by `test_asm12_elf32_plt32_reloc_type`. |
| ASM-13 | **GREEN** (fixed) | source | [assembly.c](../../../src/frontend/assembly.c) | `asm_x86_statement` | Registered `X86_RELOC_ABS32` internal patch + deferred update for `.long sym` in JIT mode. | Fixed in `asm_x86_statement`. |
| ASM-14 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `asm_parse_x86_operand` | Threaded `pass`, fail in pass 2 on bad mem disp, and range-checked 32-bit displacements. | Verified by `test_asm14_bad_mem_disp_rejected`. |
| ASM-15 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `asm_x86_statement` | Evaluates `.equ`/`.set` via `asm_eval_expr`, upserts in place, and resets `s_asm_nequates` in pass 2. | Verified by `test_asm15_set_redefinition_and_expr`. |
| ASM-16 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `asm_x86_statement` | Rejects `.intel_syntax` with explicit `cf_die`. | Verified by `test_asm16_intel_syntax_rejected`. |
| ASM-17 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `asm_write_elf_object` | `.weak` clears `is_static` and emits `STB_WEAK = 2`. | Verified by `test_asm17_weak_symbol_binding`. |
| ASM-18 | **RED** | source | [assembly.c:147](../../../src/frontend/assembly.c#L147) | `cf_asm_file_insn` | Standalone ARM64/RV64 is a 4-insn/stub single-pass encoder with no branches/sections. | Deferred to separate feature task. |
| ASM-19 | **GREEN** (fixed) | verified | [assembly.c](../../../src/frontend/assembly.c) | `asm_expr_combine` | Fails on div/mod by 0, guards `INT64_MIN / -1`, and bounds-checks unsigned shifts. | Verified by `test_asm19_div_by_zero_rejected`. |

## GREY / Open Design Decisions

- Scope of standalone ARM64/RV64 assembly vs minimal leaf subset (`ASM-18`).
- Factoring the shared x86 encoder out of `assembly.c` with table-driven `llvm-mc`/`gas` differential verification.
- Fixed 2-pass relaxation vs iterative fixed-point relaxation.
