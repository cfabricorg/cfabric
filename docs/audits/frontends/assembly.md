# `assembly` Frontend Audit

- **Baseline commit:** `0bb9f522d`
- **Scope:** `src/frontend/assembly.h`, `src/frontend/assembly.c` (5,652 LOC)
- **Overall verdict:** **BLACK** (12 `BLACK`, 6 `RED`, 1 `ORANGE` — multiple silent wrong x86/x64 machine-code encodings, ELF32 reloc type 27 vs 4, multi-line `/* */` & `.comm` SIGSEGVs, link-mode double offset, and 4-instruction RV64/stub ARM64 standalone assembler)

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
| ASM-01 | **BLACK** | source | [assembly.c:4218](../../../src/frontend/assembly.c#L4218) | `x86_asm_encode_impl` | `arpl` reverses operand check and passes `X86A_REG` to `x86_emit_mem` (garbage ModRM/SIB). | Require 16-bit reg `a0` and reg/mem `a1`. |
| ASM-02 | **BLACK** | source | [assembly.c:3823](../../../src/frontend/assembly.c#L3823) | `x86_asm_encode_sse` | `movq %xmm, %gp` swaps `regop`/`rmop`; SSE mem dsts (`pxor`/`movlps`) silently encode reg-reg. | Fix `regop = a0; rmop = a1;` and reject invalid SSE mem dsts. |
| ASM-03 | **BLACK** | source | [assembly.c:3765](../../../src/frontend/assembly.c#L3765) | `x86_asm_encode_sse` | `pshufhw`/`pshuflw`/`pshufw` all emit `0x66` prefix (`pshufd`); invalid `psradq`; unchecked `imm8`. | Emit `0xF3`/`0xF2` for `pshufhw`/`pshuflw`; range-check `imm8`. |
| ASM-04 | **BLACK** | verified | [assembly.c:3930](../../../src/frontend/assembly.c#L3930) | `x86_asm_encode_impl` | `scas` table swaps byte/word opcodes (`0xAF`/`0xAE` instead of `0xAE`/`0xAF`). | Fix to `{"scas", 0xAE, 0xAF}`. |
| ASM-05 | **BLACK** | verified | [assembly.c:4786](../../../src/frontend/assembly.c#L4786) | `x86_asm_encode_impl` | ALU `reg, mem` passes `a0->seg` instead of `a1->seg`, dropping `%gs:`/`%fs:` prefix. | Pass `a1->seg` to `x86_prefix`. |
| ASM-06 | **BLACK** | verified | [assembly.c:4477](../../../src/frontend/assembly.c#L4477) | `x86_asm_encode_impl` | 3-op `imul $imm, %r8, %rax` omits `REX.B`, encoding `%rax` instead of `%r8`. | Pass `src` directly as `rmop` to `x86_prefix`. |
| ASM-07 | **BLACK** | verified | [assembly.c:5441](../../../src/frontend/assembly.c#L5441) | `x86_asm_encode_impl` | `invpcid` emits `0F 38 F3` instead of `66 0F 38 82`. | Emit `66` + `x86_prefix` + `0F 38 82`. |
| ASM-08 | **BLACK** | source | [assembly.c:5263](../../../src/frontend/assembly.c#L5263) | `x86_asm_encode_impl` | `invept`/`invvpid` pass `NULL` `regop`, dropping `REX.R` for `%r8`..`%r15`. | Pass `reg` as `regop` to `x86_prefix`. |
| ASM-09 | **BLACK** | source | [assembly.c:2879](../../../src/frontend/assembly.c#L2879) | `asm_x86_strip_comment` | Multi-line `/* */` searches past EOL -> `size_t` underflow in `memmove` (SIGSEGV). | Strip block comments once in a read-only pre-pass. |
| ASM-10 | **BLACK** | source | [assembly.c:3375](../../../src/frontend/assembly.c#L3375) | `cf_assemble_x86_file` | `.comm` has `data.data == NULL` -> `memcpy` SIGSEGV in JIT mode; pass-2 growth overflows next section. | Zero-fill `nobits`; verify `sec_base` convergence; bounds-check `jit_buf`. |
| ASM-11 | **BLACK** | source | [assembly.c:346](../../../src/frontend/assembly.c#L346) | `cf_asm_patch_extern_relocs` | Double-adds `s_asm_sec_base` in link mode; 4-bit `sec << 28` wraps for `sec >= 16`. | Store separate `sec`/`off` fields and resolve once. |
| ASM-12 | **BLACK** | source | [assembly.c:3174](../../../src/frontend/assembly.c#L3174) | `asm_write_elf_object` | ELF32 `X86_RELOC_PLT32` emits type `27` (`R_386_TLS_GD_POP`) instead of `4`. | Map `X86_RELOC_PLT32` to `4`; reject `ABS64` on ELF32. |
| ASM-13 | **RED** | source | [assembly.c:2682](../../../src/frontend/assembly.c#L2682) | `asm_x86_statement` | `.long sym` in JIT mode never registers an `ABS32` internal patch. | Register `X86_RELOC_ABS32` patch matching `width == 1/2/8`. |
| ASM-14 | **RED** | source | [assembly.c:794](../../../src/frontend/assembly.c#L794) | `asm_parse_x86_operand` | Unparseable mem disp silently becomes `0(%reg)` even in pass 2; 64-bit disp truncated. | Pass `ctx->pass`, fail in pass 2, range-check disp32. |
| ASM-15 | **RED** | source | [assembly.c:2288](../../../src/frontend/assembly.c#L2288) | `asm_x86_statement` | `.equ`/`.set` skips expr eval, duplicates across passes, never updates existing equate. | Evaluate via `asm_eval_expr`, upsert in place, reset between passes. |
| ASM-16 | **RED** | source | [assembly.c:2285](../../../src/frontend/assembly.c#L2285) | `asm_x86_statement` | `.intel_syntax` silently ignored as no-op; `.type`/`.size` dropped. | Fail closed on `.intel_syntax`; record ELF symbol type/size. |
| ASM-17 | **ORANGE** | source | [assembly.c:3030](../../../src/frontend/assembly.c#L3030) | `asm_write_elf_object` | `.weak` never emits `STB_WEAK` (only `0` or `1`). | Clear `is_static` on `.weak` and emit `STB_WEAK = 2`. |
| ASM-18 | **RED** | source | [assembly.c:147](../../../src/frontend/assembly.c#L147) | `cf_asm_file_insn` | Standalone ARM64/RV64 is a 4-insn/stub single-pass encoder with no branches/sections. | Implement full two-pass assemblers or diagnose unsupported scope cleanly. |
| ASM-19 | **RED** | source | [assembly.c:1724](../../../src/frontend/assembly.c#L1724) | `asm_expr_combine` | Div/mod by 0 silently returns `0`; unchecked signed shifts & `INT64_MIN / -1` UB. | Fail on div-by-0, guard `INT64_MIN / -1`, shift in `uint64_t`. |

## GREY / Open Design Decisions

- Scope of standalone ARM64/RV64 assembly vs minimal leaf subset (`ASM-18`).
- Factoring the shared x86 encoder out of `assembly.c` with table-driven `llvm-mc`/`gas` differential verification.
- Fixed 2-pass relaxation vs iterative fixed-point relaxation.
