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
| ColdFire / m68k | 68000, **Sega Genesis** | experimental - Genesis cartridge ROMs with a VDP example (see [`genesis-target.md`](genesis-target.md)) |
| Xtensa | Xtensa LX6/LX7 | experimental |
| PowerPC | **PPC32** | experimental - bare-metal, FP, object output, atomics (see [`ppc32-target.md`](ppc32-target.md)) |
| MIPS | **MIPS32**, **PlayStation 1**, **Nintendo 64** | experimental - bare-metal, FP, object output, atomics (see [`mips32-target.md`](mips32-target.md)); the PS1 flavour is little-endian MIPS I and emits PS-X EXE (see [`ps1-target.md`](ps1-target.md)); the N64 flavour is big-endian MIPS III and emits a cartridge ROM (see [`n64-target.md`](n64-target.md)) |
| s390x | **s390x (Linux and z/OS)** | experimental - ELF64 objects and linking for Linux and simulated z/OS, integer subset (see [`s390x-target.md`](s390x-target.md)) |
| SPARC32 / SPARC64 | - | not started |
| LoongArch | **LoongArch64** | [LA64 LP64D](loongarch64-target.md), QEMU virt images, standalone Linux executables and ELF64 objects |
| OpenRISC | **OpenRISC 1000 (or1k)** | experimental - bare-metal, FP, object output, atomics (see [`or1k-target.md`](or1k-target.md)) |
| AVR | **AVR5 (ATmega328P)** | [Raw flash and Intel HEX firmware](avr-target.md), tested on QEMU |
| RX | - | not started |
| Hexagon | - | not started |
| legacy (Alpha, CRIS, HPPA, MicroBlaze, Nios2, SH4, TriCore) | - | not started |

CFabric also targets non-QEMU ISAs (Z80, 6502, 65816, Game Boy SM83, PDP-11,
8086 real mode) and non-ISA outputs (Verilog HLS, PTX/HIP/MSL).

## ARM32 backlog

Done: A32 integer subset incl. 64-bit integers, switch tables, bulk copies,
alloca, bit intrinsics, VFP f32/f64; ELF32 object output + ARM linker target;
Thumb-2 (`--density`) emitter for the integer subset; linear-scan register
allocation for A32 (integer + VFP) and Thumb (r5-r7).

Remaining:
- [ ] Thumb density tuning: positive-offset slot addressing to unlock 16-bit
      `ldr`/`str` forms, shorter address materialisation. Today T32 is correct
      but only ~3.5% smaller on the kernel example and larger on wide-int code.
- [x] Floating point in Thumb mode (VFP T32 encodings), variadic
      definitions and 32-bit atomics; the T32 target now passes all 50
      coverage programs.
- [ ] NEON / SIMD (currently disabled for the target).
- [x] 32-bit atomics (`LDREX`/`STREX`).
- [ ] 64-bit atomics, inline asm, TLS.
- [ ] In-process A32 JIT - requires porting CFabric itself to a 32-bit ARM host
      first (`HOST_ARCH` currently accepts only ARM64/x64/RV64).
- [x] Run the ARM32 backend across the wider `tests/programs/` suite: every
      program compiles and runs with host-matching output under QEMU.

## RV32 backlog

Done: integer emitter (64-bit integers via the frontend's limb lowering),
linear-scan register allocation into `s1`/`s2`-`s11` (`CF_NO_REGALLOC=1`
restores spill-all), f32/f64 with the F/D extensions, ILP32D argument staging
including FP stack arguments, dense switch tables, bulk copies, alloca, bit
intrinsics, RVC (`--density`), ELF32 object output (`-c`), constant
rematerialisation of spilled wires, 64-bit integer memory loads/stores, and
the bare-metal ELF32 image for `qemu-system-riscv32 -M virt`.

Run coverage is 50/50. Remaining:
- [ ] In-tree linker target applier (external `riscv64-elf-ld` works today).
- [ ] Atomics (A extension), inline asm, TLS.
- [x] Variadic definitions and `va_list` (a0-a7 home below the incoming sp,
      coerced floating-point arguments).
- [ ] Single-hart only: no `cf_run_parallel` dispatcher in the boot stub.

## PPC32 backlog

Done: integer emitter (64-bit integers, kept consistent with the target word
order), linear-scan register allocation into `r14`-`r30` (`CF_NO_REGALLOC=1`
restores spill-all), classic-FPU f32/f64 with `f1`-`f8` arguments and FP
stack arguments, CR-based comparisons, alloca, switch tables, bulk copies,
bit intrinsics, 32-bit atomics (`lwarx`/`stwcx.`), constant rematerialisation
of spilled wires, ELF32 object output (`-c`) and the bare-metal big-endian
image for `qemu-system-ppc -M bamboo`.

Remaining:
- [ ] In-tree linker target applier (external `ld.lld` works today).
- [ ] 8/16-bit atomics and 64-bit atomics (the word-sized `lwarx` is the limit).
- [ ] AltiVec / SPE SIMD, inline asm, TLS.
- [ ] Single-hart only: no `cf_run_parallel` dispatcher in the boot stub.
- [x] Variadic definitions and `va_list` (parameter-area home, the ABI's
      eight-word parameter area reserved on every call).
- [x] Run the backend across the wider `tests/programs/` suite: 50/50
      compile, run under QEMU and match the host reference.

## MIPS32 backlog

Done: integer emitter for the MIPS32r2 core instruction set
(arithmetic, HI/LO multiply/divide, bit intrinsics, comparisons, select,
switch jump tables, block copies, alloca, 64-bit integers), linear-scan
register allocation into `$s0`-`$s7` (`CF_NO_REGALLOC=1` restores spill-all),
COP1 f32/f64 including conversions and comparisons, O32 argument staging,
32-bit atomics (`ll`/`sc`), ELF32 object output (`-c`) and the bare-metal
big-endian image for `qemu-system-mips -M malta`.

Remaining:
- [ ] Fill branch delay slots instead of emitting `nop` (correctness is
      there; this is a size/speed optimisation).
- [ ] In-tree linker target applier (external `ld.lld` works today).
- [ ] 8/16-bit atomics and 64-bit atomics (the word-sized `ll`/`sc` is the
      limit).
- [ ] MDMX / MSA SIMD, inline asm, TLS.
- [x] Variadic definitions and `va_list` (o32 `a0-a3` home, FP arguments
      coerced to integer words, named FP parameters read from the core bank).
- [x] Run the backend across the wider `tests/programs/` suite: 50/50
      compile, run under QEMU and match the host reference.
- [ ] Register allocation for double-precision FP wires (Flip-Flops and f32
      wires are coloured).

## OpenRISC backlog

Done: integer emitter for the OpenRISC 1000 core instruction set
(ALU, shifts, multiply/divide, l.fl1-based bit intrinsics, SR[F]-based
comparisons, select, switch jump tables, block copies, alloca, 64-bit
integers), linear-scan register allocation into the callee-saved file
`r14`-`r31` (`CF_NO_REGALLOC=1` restores spill-all), single/double floating
point, 8/16/32-bit atomics (`l.lwa`/`l.swa` on the aligned word),
ELF32 object output (`-c`) and the bare-metal big-endian image for
`qemu-system-or1k -M or1k-sim`.

Remaining:
- [ ] Fill branch delay slots instead of emitting `l.nop`.
- [ ] In-tree linker target applier and a real link test for the object
      output (no OpenRISC toolchain on the test machine).
- [ ] 64-bit atomics (the word-sized `l.lwa`/`l.swa` is the limit).
- [ ] SIMD, inline asm, TLS.
- [x] Software `sqrt`, `floor`, `fabs`.
- [x] Variadic definitions and `va_list` (r3-r8 home below the linkage saves).
- [x] Run the backend across the wider `tests/programs/` suite: 50/50
      compile, run under QEMU and match the host reference.
- [ ] Register allocation for double-precision FP wires (Flip-Flops and f32
      wires are coloured; the FPU shares the GPR file).

## s390x backlog

Done: integer emitter, spill-all framing, internal `r2`-`r6` calling
convention, Linux static ELF64 image with a syscall `_start`, ET_REL object
with `.rela.text`/`.rela.data`, literal-pool address materialisation,
variadic `va_list` and big-endian ELF64 linking. Experimental z/OS images
support a parameter-list entry point, IBM-1047 narrow literals and
side-deck import binding under the simulator.

Remaining:
- [ ] Floating point (f32/f64 arithmetic, conversions, FP `printf`).
- [ ] SIMD/vector facility, 128-bit integers, inline assembly, TLS.
- [ ] Atomics (`CS`/`CSG`, `LAAG`, ...).
- [ ] Register allocation (the emitter is spill-all).
- [ ] Dynamic linking (`PT_INTERP`, PLT/GOT, `__libc_start_main`); use `-c`.
- [ ] Native z/OS GOFF, XPLINK, Language Environment startup and DLL loading.

## Current focus

All five 32-bit QEMU targets - ARM32 (A32 and Thumb), RV32, PPC32, MIPS32 and
OpenRISC 1000 - have bare-metal emitters, FP, object output, atomics (PPC32,
MIPS32, OpenRISC), integer and FP register allocation and constant
rematerialisation.  The coverage matrix (below) drives what is left: in-tree
linker appliers, floating-point `printf`, and the per-target failures it
reports.

## Order of work

1. **RISC-V 32** - done for the first pass (bare-metal, RVC, object output);
   the in-tree linker target remains.
2. **PowerPC 32** - done for the first pass (bare-metal, FP, object output,
   atomics).
3. **MIPS32** - done for the first pass (bare-metal, FP, object output,
   atomics).
4. **OpenRISC 1000** - done for the first pass (bare-metal, FP, object
   output, atomics); **s390x** - done for the first pass (Linux/z/OS ELF64
   images and objects, EBCDIC literals); next **MIPS64, PPC64, SPARC32/64**.
5. **SH4** and the legacy targets only when a concrete use case appears.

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

### QEMU integration notes

Hard-won details when booting a bare-metal image under a new QEMU machine:

- Find the console the board actually wires up - often not serial 0 - and its
  bus address. Use `info mtree` / `info qtree` in the QEMU monitor or the
  machine's source under `hw/<arch>/`. MIPS malta's UART is the *third* serial
  at `0xbf000900`; PPC bamboo's is the NS16550A at `0xef600300`.
- Check where `-kernel` loads the image and what else occupies low memory.
  QEMU's malta bootloader writes its argument block at physical `0x2000`, so
  the MIPS image starts at `0x80100000` (physical 1 MB) - an overlapping
  PT_LOAD makes QEMU refuse to boot.
- Program-header addresses are interpreted by the board's loader (malta
  translates kseg0 addresses to physical memory), so link the image where the
  machine expects it and let the loader do the mapping.
- The image usually never exits: have the test harness time out and collect
  the console output.
- MIPS-style delay slots: emit a `nop` after every branch first, then fill
  the slots as an optimisation.

### Coverage matrix

`tests/coverage/target_matrix.py` (`make test-coverage`) compiles every
`tests/programs/*.c` on every 32-bit target and groups the rejections by
diagnostic; `--run` (`make test-coverage-run`) prepends
`tests/baremetal/mini_libc.c` and boots each program under its QEMU machine,
comparing stdout with a native build.

Bare-metal `printf` is expanded by the C frontend into a fixed-arity runtime
call (`__cf_printf8` / `__cf_printf16`) on targets that do not implement
variadic definitions; the runtime implements the formatter (all integer
widths, `%s`, `%c`, `%p`, `%f`, flags/width/precision) plus the
string/memory/heap helpers the corpus uses, and `vsnprintf` over a real
`va_list`.  ARM32, MIPS32, RV32, PPC32 and OpenRISC compile variadic
definitions themselves: `va_list` is a plain pointer into a home block of
the argument registers saved contiguously with the caller's stack arguments,
and floating-point `...` arguments are coerced to integer words (a double is
its two-word bit pattern), as on AAPCS32.  The per-target home is r0-r3 for
ARM32, a0-a3 for MIPS32, a0-a7 for RV32, r3-r10 for PPC32 and r3-r8 for
OpenRISC.  PPC32 keeps named floating-point parameters in the FP bank (it
has no 64-bit GPR-to-FPR move), so `va_start` skips them there.

Big-endian targets (PPC32, MIPS32, OR1K) surface a shared class of bugs:

- 8-byte globals must be 8-byte aligned. The bare-metal image writer and the
  emitter's global-address base have to round the data arena start
  identically, or the code addresses globals 4 bytes off from where the boot
  stub zeroes them (MIPS `sdc1`/`ldc1` then trap).
- Bit numbering is LSB-first in the *value*, so any access wider than a byte
  is endian-dependent: bit-field read-modify-write and sub-width
  store-to-load forwarding must be restricted to the byte model on
  big-endian targets.
- A test that puns bytes through casts (`13`, `17`) is endian-dependent by
  design; a mismatch there is not a backend bug.

OpenRISC specifics worth remembering:

- QEMU's default `or1200` CPU model has no double-precision FPU, so every
  `lf.*.d` raises an illegal instruction and the core spins in the exception
  vector.  Run the matrix with `-cpu any`; double support needs ORFPX64A32.
- A double is a raw word pair in the shared GPR file, high word first, both
  for arguments (register and stack) and for returns (`r11:r12`).
- `lf.ftoi.d` produces a 64-bit integer pair: the high word in `rD` and the
  low word in `rD+1`.  Every 32-bit result is the low word, so read `rD+1`;
  the unsigned 2^31 adjustment is unnecessary for doubles.

The matrix is the per-target backlog: a program that *differs* names a real
backend bug, a rejection names a missing feature.  Host comparisons are LP64
while the targets are ILP32, so programs that print `sizeof(long)` or pointer
differences differ by design and should be read as such.
