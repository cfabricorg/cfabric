# QEMU-architecture target roadmap

Goal: extend CFabric's native backends to every architecture family that
QEMU's system emulator supports, so any QEMU target is also a CFabric output
target. QEMU 11.1 documents these families:

Arm, AVR, LoongArch, ColdFire/m68k, MIPS (and nanoMIPS), OpenRISC, PowerPC,
RISC-V, RX, s390x, SPARC32, SPARC64, x86, Xtensa, Hexagon - plus the legacy
Alpha, CRIS, HPPA, MicroBlaze, Nios2, SH4 and TriCore builds.

## Coverage

| QEMU family | CFabric target | State |
| :--- | :--- | :--- |
| Arm | ARM64 (AArch64), **ARM32 (AArch32)** | ARM64 mature; ARM32 experimental (see [`arm32-target.md`](arm32-target.md)) |
| x86 | x86-64, IA-32, 8086 | mature |
| RISC-V | RV64, **RV32** | RV64 experimental; RV32 experimental - bare-metal, RVC, object output (see [`rv32-target.md`](rv32-target.md)) |
| ColdFire / m68k | 68000 | experimental |
| Xtensa | Xtensa LX6/LX7 | experimental |
| PowerPC | **PPC32** | experimental - bare-metal, FP, object output, atomics (see [`ppc32-target.md`](ppc32-target.md)) |
| MIPS | - | not started |
| s390x | - | not started |
| SPARC32 / SPARC64 | - | not started |
| LoongArch | - | not started |
| OpenRISC | - | not started |
| AVR | - | not started |
| RX | - | not started |
| Hexagon | - | not started |
| legacy (Alpha, CRIS, HPPA, MicroBlaze, Nios2, SH4, TriCore) | - | not started |

CFabric also targets non-QEMU ISAs (Z80, 6502, Game Boy SM83, PDP-11, 8086
real mode) and non-ISA outputs (Verilog HLS, PTX/HIP/MSL).

## ARM32 backlog

Done: A32 integer subset incl. 64-bit integers, switch tables, bulk copies,
alloca, bit intrinsics, VFP f32/f64; ELF32 object output + ARM linker target;
Thumb-2 (`--density`) emitter for the integer subset.

Remaining:
- [ ] Thumb density tuning: positive-offset slot addressing to unlock 16-bit
      `ldr`/`str` forms, shorter address materialisation. Today T32 is correct
      but only ~3.5% smaller on the kernel example and larger on wide-int code.
- [ ] Floating point in Thumb mode (VFP T32 encodings).
- [ ] NEON / SIMD (currently disabled for the target).
- [ ] Atomics (LDREX/STREX), inline asm, TLS.
- [ ] In-process A32 JIT - requires porting CFabric itself to a 32-bit ARM host
      first (`HOST_ARCH` currently accepts only ARM64/x64/RV64).
- [ ] Run the ARM32 backend across the wider `tests/programs/` suite.

## RV32 backlog

Done: spill-all integer emitter (64-bit integers via the frontend's limb
lowering), f32/f64 with the F/D extensions, ILP32D argument staging including
FP stack arguments, dense switch tables, bulk copies, alloca, bit intrinsics,
RVC (`--density`), ELF32 object output (`-c`), and the bare-metal ELF32 image
for `qemu-system-riscv32 -M virt`.

Remaining:
- [ ] In-tree linker target applier (external `riscv64-elf-ld` works today).
- [ ] Atomics (A extension), inline asm, TLS.
- [ ] Variadic floating-point arguments (the frontend gates `va_list` to the hosted 64-bit targets).
- [ ] Single-hart only: no `cf_run_parallel` dispatcher in the boot stub.
- [ ] Tune the emitter: a full register allocator instead of spill-all.

## PPC32 backlog

Done: spill-all integer emitter (64-bit integers, kept consistent with the
target word order), classic-FPU f32/f64 with `f1`-`f8` arguments and FP
stack arguments, CR-based comparisons, alloca, switch tables, bulk copies,
bit intrinsics, 32-bit atomics (`lwarx`/`stwcx.`), ELF32 object output
(`-c`) and the bare-metal big-endian image for `qemu-system-ppc -M bamboo`.

Remaining:
- [ ] In-tree linker target applier (external `ld.lld` works today).
- [ ] 8/16-bit atomics and 64-bit atomics (the word-sized `lwarx` is the limit).
- [ ] AltiVec / SPE SIMD, inline asm, TLS.
- [ ] Single-hart only: no `cf_run_parallel` dispatcher in the boot stub.
- [ ] Run the backend across the wider `tests/programs/` suite.
- [ ] Tune the emitter: a full register allocator instead of spill-all.

## Current focus

The three 32-bit QEMU targets - ARM32, RV32 and PPC32 - are on `main` with
their bare-metal emitters, RVC (ARM32/RV32), FP (all three), object output
(ARM32/RV32/PPC32) and PPC32 atomics. The next architecture is MIPS32. The
in-tree linker applier for RISC-V and PowerPC and a shared register allocator
are the main cross-cutting follow-ups.

## Order of work

1. **RISC-V 32** - done for the first pass (bare-metal, RVC, object output);
   the in-tree linker target remains.
2. **PowerPC 32** - done for the first pass (bare-metal, FP, object output,
   atomics); then **MIPS32** - exercise delay slots, a different ABI
   complexity.
3. **MIPS64, PPC64, SPARC32/64, s390x, OpenRISC, LoongArch64**.
4. **AVR, SH4** and the legacy targets only when a concrete use case appears.

## Adding a target - the checklist

Per ISA, the ARM32 work is the template:

1. `src/ir/cfabric_ir.h`: `ARCH_*` id, data-model predicates (ILP32/ILP64,
   endianness, wide-int support), emitter declarations.
2. `src/ir/pnr.c`: register partition (or the spill-all milestone).
3. `src/ir/codegen.c` + `src/main.c`: dispatch, `--arch` aliases, output gates.
4. `src/arch/<isa>_enc.[ch]`: encoders, diff-tested against a vendor/LLVM
   assembler.
5. `src/arch/bitstream_<isa>.c`: the netlist emitter.
6. `src/arch/bm_<isa>.c`: image/boot stub for the QEMU machine.
7. Object writer (`elf*_<isa>.c`) and a linker target applier.
8. Tests: encoder diff, a bare-metal differential probe under QEMU, and the
   object link round trip; plus `docs/<isa>-target.md`.
