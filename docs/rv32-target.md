# RV32 target (`--arch=rv32`)

`--arch=rv32` compiles C to RISC-V 32-bit machine code (RV32IMAFD, ILP32D)
and writes a bootable bare-metal ELF32 image for QEMU's RISC-V `virt`
machine:

```sh
./cfabric --bare-metal --arch=rv32 -o kernel.elf app.c
qemu-system-riscv32 -M virt -bios none -m 128M -nographic -kernel kernel.elf
```

## Model

`src/arch/bitstream_rv32.c` is a linear-scan register-allocating emitter.
PnR (`src/ir/pnr.c`) colours integer Flip-Flops and wires into `s1` and
`s2`-`s11` by live interval, spilling to frame slots when intervals overlap
(`CF_NO_REGALLOC=1` restores spill-all). `s0` is the frame pointer, slots are
8-byte spaced (a double needs a full home; an integer word leaves the upper
half unused), and the callee-saved registers are saved above the slots.
Floating-point Flip-Flops are coloured into `fs0`/`fs1` and `fs2`-`fs11`
(a double is one FPR on RV32). FP wires are coloured too, except values whose
frame slot the emitter uses as multi-word scratch (`CONST`, `FFLOOR`, FP
memory stores and their operands). Spilled integer constants are
rematerialised at each use instead of round-tripping through a slot. Local
memory - 64-bit integer objects, VLAs and `va_list` storage - sits below the
slots.

The C frontend lowers 64-bit integers on 32-bit targets into machine-word IR
(`ty_is_wide_int` in `src/ir/cfabric_ir.h`): a `long long` value is the
address of an 8-byte little-endian object, and arithmetic is expanded into
32-bit limb operations. The emitter therefore only widens at ABI boundaries
(argument staging, returns, call results) and for memory copies.

## ABI

ILP32D as in the RISC-V psABI:

- `a0`-`a7` carry integer arguments; a 64-bit integer takes an even-aligned
  register pair or an 8-byte-aligned stack slot. `fa0`-`fa7` carry floating
  point arguments, and further FP arguments go on the stack (8-byte aligned
  for doubles).
- Results are in `a0`/`a1` (64-bit integers) and `fa0` (float/double).
- `s0`-`s11` are callee saved; `sp` is 16-byte aligned at calls.

## Bare-metal layout

`src/arch/bm_rv32.c` writes an ELF32 `EM_RISCV` image with a 256-byte M-mode
boot stub at `0x80000000` (QEMU virt DRAM):

| Address | Contents |
| :--- | :--- |
| `0x80000000` | Boot stub: park non-boot harts, enable the FPU, set `sp`, zero the data arena, call init + main, power off through the SiFive test finisher |
| `0x80000100` | Compiled code + literal pool |
| `0x80180000` | String literal pool |
| `0x80200000` | Zero-initialised global data arena |
| `0x81000000` | Stack top |

Console output goes to the NS16550A UART at `0x10000000`; `putchar` and
`exit`/`abort` are mapped to it in bare-metal mode.

## Testing

`--density` enables RVC (compressed instructions) for the ALU, load/store,
move, shift and stack-adjustment forms; the shared RV64C encoders in
`src/arch/rv64_enc.c` are used for the RV32-valid subset. Control flow stays
32-bit so fixup patching never depends on an instruction's width. On the
probe this shrinks the code from 34768 to 30408 bytes (-12.5%).

`tests/test_rv32_qemu.py` (also `make test-rv32-qemu`) builds
`tests/rv32/probe.c` for RV32 and natively, boots the RV32 image under
`qemu-system-riscv32` and requires the two outputs to be byte-identical (72
lines), in both the default and `--density` modes. The probe covers the integer subset, 64-bit integers, dense switch
tables, bulk struct copies, `__builtin_alloca`, `popcount`/`clz`/`ctz`, and
f32/f64 arithmetic, conversions and comparisons.

## Object output

`-c` writes an ELF32 `EM_RISCV` relocatable object (`src/arch/elf32_riscv.c`)
with RELA relocations - `R_RISCV_HI20`/`R_RISCV_LO12_I` for address pairs,
`R_RISCV_JAL` for calls and `R_RISCV_32` for data - and one `.text.<name>`
section per function for `--gc-sections`. `tests/test_rv32_object.py` links it
with `riscv64-elf-ld` against a startup stub and runs the image under QEMU.

## Not implemented yet

- The in-tree linker has no RISC-V target applier, so object linking goes
  through an external linker (`--link` is not available for RV32).
- In-process execution: there is no RV32 JIT path; the target is
  bare-metal/cross only.
- Atomics, inline asm, TLS, SIMD, variadic floating-point arguments, and
  `cf_run_parallel` (the RV32 boot stub is single-hart).

See [`target-roadmap.md`](target-roadmap.md) for the wider QEMU-architecture
plan.
