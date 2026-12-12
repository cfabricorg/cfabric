# ESP32 / ESP32-S2 / ESP32-S3 (Xtensa LX6/LX7) Backend — Plan & Progress

**Goal:** a CFabric target for the Xtensa ESP32 family, emitted as firmware
(AOT), usable both as a bare-metal image and as ESP-IDF-linkable objects.
Scope confirmed with the maintainer: **ESP32/S3 first**, **firmware**, **both
delivery modes**, **both milestones** (QEMU-bootable ELF + real IDF object).

> Status: **M0–M4 complete for the 32-bit integer subset.**
> `--arch=xtensa --bare-metal -o x.elf` compiles C and boots under
> `qemu-system-xtensa -M sim` (`make test-xtensa-qemu`, 18 programs in both
> default and `--density` modes). The encoder is validated byte-for-byte
> against `xtensa-esp-elf-as` (`make test-xtensa-enc`, 89/89), including the
> 16-bit density forms. `--density` cuts instruction bytes by roughly 22% on
> the QEMU kernel set (`make density-report`). Not yet: ESP-IDF / windowed ABI
> (M5), floating point, 64-bit integers, global initializers, libc/externs and
> atomics.

---

## 1. Why Xtensa is a from-scratch backend

Unlike RV32 (which could fork `bitstream_rv64.c`), Xtensa shares no encoding with
any existing backend. It also differs from the LP64 targets in ways that reach the
front end:

| Property | ESP32/S2/S3 |
| :--- | :--- |
| Data model | **ILP32** — 4-byte pointers, `long`, `size_t`, `ptrdiff_t` |
| `char` | **unsigned** (`__CHAR_UNSIGNED__`) |
| Endianness | little (`__XTENSA_EL__`) |
| Instructions | 24-bit base + optional 16-bit density (emitted under `--density`) |
| Registers | 16 `a0..a15`; **no hardwired zero**, no condition codes |
| Comparisons | no `eq`/`lt` result instructions — lower through branches |
| ABI | **call0** first (simple), **windowed** later for ESP-IDF |
| FPU | none on ESP32/S2/S3 → `float`/`double` need soft-float |
| 64-bit ints | no 64-bit registers → pairs or soft helpers (not yet) |

Validated compiler macros (`xtensa-esp-elf-gcc -mabi=call0 -dM -E`):
`__SIZEOF_POINTER__ 4`, `__SIZEOF_LONG__ 4`, `__SIZEOF_SIZE_T__ 4`,
`__SIZEOF_WCHAR_T__ 2`, `__SIZEOF_LONG_LONG__ 8`, `__xtensa__`,
`__XTENSA__`, `__XTENSA_EL__`, `__XTENSA_CALL0_ABI__`, `__CHAR_UNSIGNED__`.

### call0 ABI (from GCC output)

- `a0` return address (save it in a non-leaf frame)
- `a1` stack pointer
- `a2..a7` integer arguments; `a2` returns the value
- `a12..a15` callee-saved
- `a2..a11` caller-saved
- arguments 7+ at `[sp + 0]`, `[sp + 4]`, … (caller reserves the outgoing area)
- 16-byte stack alignment at a call

## 2. Encoding model (validated)

`src/xtensa_enc.c` / `src/xtensa_enc.h` encode the core integer ISA. Every helper
is checked against the official assembler by `tests/backends/xtensa/test_xtensa_enc.py`; the
probe prints `"<asm>\t<word>"` and the test assembles the same text with
`xtensa-esp-elf-as --no-transform` and compares words.

Key layouts (all confirmed against real bytes):

- **RRR**: `(op8 << 16) | (r << 12) | (s << 8) | (t << 4)`
  (`add`=0x80, `sub`=0xC0, `and`=0x10, `or`=0x20, `xor`=0x30, `mull`=0x82,
  `quos`=0xD2, `quou`=0xC2, `rems`=0xF2, `remu`=0xE2, `min`=0x43, `max`=0x53)
- **ADDI**: `(imm8 << 16) | (0xC << 12) | (s << 8) | (dest << 4) | 2`
- **MOVI**: 12-bit signed, high nibble at bits 8..11
- **Loads/stores**: `(imm/scale << 16) | (op_hi << 12) | (base << 8) | (dest << 4) | 2`
  (`l32i`=0x2, `s32i`=0x6, `l8ui`=0x0, `s8i`=0x4, `l16ui`=0x1, `l16si`=0x9, `s16i`=0x5)
- **Branches (two-reg)**: `disp8` at bits 16..23, relative to `pc + 4`
- **BEQZ/BNEZ**: `disp12` at bits 12..23 (wider than the two-register forms)
- **J**: 16-bit signed displacement in 4-byte units at bits 8..23;
  **CALL0**: 20-bit signed byte displacement at bits 4..23 (its top bits are
  sign, not unused); **L32R**: `(imm16 << 8) | (dest << 4) | 1`,
  target `((pc+3)&~3) + (imm16<<2)`
- **SRL/SRA** encode the source in the `t` field (bits 4..7), unlike **SLL**
  (bits 8..11) — this was one of two real errors the oracle caught.
- Shifts: `SSL` sets `SAR = 32 - s` for `SLL`; the immediate form is
  `SSAI(32 - s)`. `SSR`/`SSAI(s)` set `SAR = s` for `SRL`/`SRA`. Pairing
  `SSAI(s)` with `SLL` shifts by `32 - s`, which is what broke indexed stores
  until the loop tests caught it.

## 3. Target plumbing (done)

- `src/cfabric_ir.h`: `ARCH_XTENSA = 7`, plus `cf_target_ilp32()`, `cf_ptr_size()`,
  `cf_long_size()`, `cf_char_is_unsigned()` as the single source of truth.
- `src/c_decl.c`: pointer size/alignment use `cf_ptr_size()`; `long` is 32-bit on
  ILP32 (only `long long` is 64-bit); plain `char` is unsigned; `size_t`,
  `ssize_t`, `intptr_t`, `uintptr_t`, `ptrdiff_t`, `wchar_t` remap to 32/16-bit.
- `src/c_lexer.c`: ILP32 `__SIZE_TYPE__`/`__PTRDIFF_TYPE__`/…, no `__LP64__`,
  `__xtensa__`/`__XTENSA__`/`__XTENSA_EL__`/`__XTENSA_CALL0_ABI__`,
  `__CHAR_UNSIGNED__`, and the `__SIZEOF_*` set.

Existing LP64 targets are unaffected (`make golden-check` 239/239 identical).

## 4. Next milestones

### M2 — PnR partition (call0) — **done**

Allocation now selected for `ARCH_XTENSA` in `src/pnr.c`:

- **PIN** (survives calls): `a12..a15` (4)
- **COMB** (caller-saved): `a8..a11` (4)
- **Reserved**: `a0` return, `a1` sp, `a2..a7` args / emitter scratch
- FP/vector slots spill until the soft-float milestone
- inlining/LICM budgets and the SIMD and if-conversion gates in `src/opt.c`
  and `src/c_synth.c` now treat Xtensa like a small-register, no-SIMD target

### M3 — emitter (`src/bitstream_xtensa.c`) — **done (integer subset)**

Implemented and exercised by `tests/backends/xtensa/test_xtensa_qemu.py`:

- prologue/epilogue: `addi a1,a1,-frame`, save `a0` in non-leaf cores and used
  `a12..a15`, restore and `ret`; parameters `<= 6` unpacked from `a2..a7`
- literals: a per-core `l32r` pool placed **before** the code (±128 KB reach)
- calls: stage args in `a2..a7`, `call0`/`callx0`, tail `j`
- ALU/mul/div/rem, shifts (`SSL`/`SSR`/`SSAI`), compares (`beq/bne/blt/bge/
  bltu/bgeu`, `beqz/bnez`), `OP_CMP` → `movi 1; b<cc>; movi 0`
- loads/stores 8/16/32, indexed (`base + idx << scale`) and immediate offsets
- Flip-Flops/spills, `OP_STACK_ADDR`/`GLOB_ADDR`/`STR_ADDR`/`CORE_ADDR`, `CLZ`
  (`nsau`), sign/zero extension
- Rejects, with a diagnostic: FP, `MEM_I64`, `>6` args, externs, varargs,
  vectors, atomics, `OP_MUX` (if-conversion is disabled for this target).

### M4 — ELF32 writer + QEMU harness (`src/bm_xtensa.c`) — **done**

- ELF32 little-endian, `EM_XTENSA` (94), `e_flags = 0x300` (call0 profile)
- reset stub at `0xFE000000` (`j` over a literal, `l32r`, `jx`)
- 32-byte entry stub at `0xD0001000`: sets `sp = 0xD7FFFFF0`, `callx0 main`,
  moves the result to `a3`, `simcall(SYS_exit)`
- code at `0xD0001020`, string pool `0xD0080000`, data arena `0xD0100000`
- `qemu-system-xtensa -M sim -cpu dc232b -semihosting -monitor none -kernel`
  runs the image; the process exit code is the C return value (mod 256)

### M5 — ESP-IDF integration — next

- emit **windowed-ABI** functions (`entry a1,N`, `call8/callx8`, `retw`) for IDF
- ELF32 relocatable objects (`EM_XTENSA`, `e_flags` ILP32) + relocations
  (`R_XTENSA_SLOT0_OP`, `R_XTENSA_32`, literal-section relocations) so IDF's
  linker can consume them
- match IDF's newlib headers, `__global_pointer$`/`gp` assumptions, and TLS
- flash image path: ESP-IDF app + partition table via `esptool`/`espflash`

## 5. Verification strategy

1. **Encoder**: `make test-xtensa-enc` — every instruction vs the Espressif
   assembler (currently **89/89**, including the 16-bit `.n` forms).
2. **Execution**: `make test-xtensa-qemu` — 18 C programs compiled to ELF32 and
   booted under `qemu-system-xtensa -M sim`, in both default and `--density`
   modes; the process exit code must match the C return value. Covers
   constants, calls, recursion, loops, arrays
   (indexed), char/short widths, shifts, `switch`, globals, local strings,
   signed/unsigned compares and `?:`.
3. **ABI / IDF**: the next milestone; link against ESP-IDF's newlib under the
   windowed ABI.
4. **Real silicon**: ESP32/S3 via `espflash`; the Espressif QEMU fork
   (`esp32`/`esp32c3` machines) can fill the gap until then.

## 6. Known constraints / later work

- **No FPU** on ESP32/S2/S3: `float`/`double` need soft-float callbacks.
- **No 64-bit registers**: `int64_t`/`uint64_t` need pairs or helpers; the
  emitter rejects `MEM_I64` for now.
- **Global initializers**: nonzero/string globals generate an init core that the
  ELF writer does not run yet (`has_init` is rejected). Zero-initialized globals
  work (the loader zero-fills the data segment).
- **No libc/externs**: there is no bare-metal libc yet, so `printf`/`malloc` and
  any `OP_EXTERN_CALL` are rejected.
- **`>6` integer arguments** are rejected (the caller-side stack-argument area is
  not emitted yet).
- **Density branches are forward-only**: `beqz.n`/`bnez.n` encode an unsigned
  6-bit displacement from `pc + 4`, so loop back-edges keep the 24-bit form.
  The emitter measures each core once with 24-bit branches and then shrinks the
  forward branches that fit; labels are 4-aligned, so those measured distances
  are upper bounds. `--density` also uses `addi.n`/`movi.n`/`l32i.n`/`s32i.n`/
  `add.n`/`mov.n`/`ret.n`.
- **Windowed ABI** is required for ESP-IDF; call0 is the bare-metal bootstrap.
- **Atomics**: LX6 has `S32C1I`; implement `OP_ATOMIC_*` after the integer core.
- **Register file**: 4 pinned (`a12..a15`) + 4 combinational (`a8..a11`); the
  inliner/LICM budgets are tuned conservatively for this small pool.
- **ESP32 vs ESP32-S3**: same LX6/LX7 integer core for this subset; S3 adds
  vector instructions, out of scope until the base target works.
