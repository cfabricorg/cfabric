# OpenRISC target (`--arch=or1k`)

`--arch=or1k` compiles C to 32-bit big-endian OpenRISC 1000 machine code and
writes a bootable bare-metal ELF32 image for QEMU's `or1k-sim` machine:

```sh
./cfabric --bare-metal --arch=or1k -o kernel.elf app.c
qemu-system-or1k -M or1k-sim -nographic -kernel kernel.elf
```

## Model

`src/arch/bitstream_or1k.c` is a linear-scan register-allocating emitter. The
frame pointer is `r2` (`$fp`); `r1` is the stack pointer. PnR
(`src/ir/pnr.c`) colours integer Flip-Flops and wires into the callee-saved
file `r14`-`r31` by live interval, spilling to frame slots when the intervals
overlap. Slots hang below the linkage/register-save area at 8-byte spacing,
and local memory (64-bit objects, VLAs) sits below the slots. The emitter
saves every callee-saved register it uses in the prologue and restores it in
the epilogue. `CF_NO_REGALLOC=1` forces the old spill-all behaviour for A/B
comparisons.

Single-precision Flip-Flops share the integer pool (the FPU register file *is*
the GPR file). Doubles still spill: they need an even/odd pair, and FP wires
always spill because the emitter uses their frame slot as multi-word scratch.

64-bit integers use the frontend's limb lowering (`ty_is_wide_int`): a value
is the address of an 8-byte object, high word first on this big-endian target.

Only caller-saved registers (`r3`-`r8`, `r10`-`r13`) are used as emitter
scratch; allocated values live in the callee-saved file.

## Delay slots

OpenRISC branches and jumps execute the following instruction before
transferring control (branch offsets are relative to the branch instruction
itself). The emitter always fills the delay slot with `l.nop` today - correct,
but a place to optimise later.

## ABI

The OpenRISC ELF ABI, followed internally:

- `r3`-`r8` carry integer arguments; a 64-bit integer takes an even-aligned
  pair (high word in the lower-numbered register) or an 8-byte-aligned stack
  slot. Further arguments are at `0(r1)` in the callee.
- Results are in `r11` (`r11`/`r12` for 64-bit integers).
- `r9` is the link register, `r1` the stack pointer (8-byte aligned).

Floating point uses the same register file (see below), so doubles follow the
same even-pair staging as wide integers.

## Bare-metal layout

`src/arch/bm_or1k.c` writes a big-endian ELF32 `EM_OPENRISC` image:

| Address | Contents |
| :--- | :--- |
| `0x00100000` | 256-byte boot stub: stack, FPU enable, data-arena zeroing, init + main, then a spin |
| `0x00100100` | Compiled code + string pool + data arena |
| `0x90000000` | first NS16550A UART console |
| `0x08000000` | Stack top (top of the 128 MB RAM window) |

The boot stub enables the FPU (`SR[FO]`) before any floating-point code runs.
`putchar` polls the UART line-status register and writes the transmit
register; `exit`/`abort` spin. The image never powers the machine off, so the
test harness stops QEMU and collects the UART output.

## Testing

`tests/test_or1k_qemu.py` (`make test-or1k-qemu`) builds `tests/or1k/probe.c`
for OpenRISC and natively, boots the image under `qemu-system-or1k -M
or1k-sim` and requires the outputs to be byte-identical (72 lines). The probe
covers arithmetic, control flow, dense switch tables, bit counting, bulk
struct copies, `__builtin_alloca`, 64-bit integers, floating point and
6-argument calls; `tests/or1k/atomics.c` is a separate 13-line atomic probe.

## Floating point

The OpenRISC FPU registers are the GPR file: a single occupies one register,
a double an even/odd pair with the high word in the even register. The backend
emits single/double arithmetic, `madd`/`msub`, comparisons and conversions
(`itof`, `ftoi`, `stod`, `dtos`) and FP memory loads/stores. Square root has
no OpenRISC hardware instruction and is not implemented.

## Atomics

The C11 atomic builtins (`__atomic_*`) are lowered to `l.lwa`/`l.swa` retry
loops for 32-bit objects (`l.swa` sets `SR[F]` on success), with `l.msync`
barriers for acquire/release and fences. Load/store, fetch/op-fetch forms,
`__atomic_exchange_n` and `__atomic_compare_exchange_n` (updating the expected
value on failure) are covered. Only 32-bit atomic objects are supported.

## Object output

`-c` writes a big-endian ELF32 `EM_OPENRISC` relocatable object
(`src/arch/elf32_or1k.c`) with REL relocations - `R_OR1K_HI_16_IN_INSN`/
`R_OR1K_LO_16_IN_INSN` for `l.movhi`/`l.ori` address pairs,
`R_OR1K_INSN_REL_26` for calls and local jumps, and `R_OR1K_32` for jump-table
entries and data - and one `.text.<name>` section per function for
`--gc-sections`.

There is no OpenRISC assembler or linker on the test machine (LLVM has no
or1k backend), so `tests/test_or1k_object.py` (`make test-or1k-object`)
verifies the object structurally - ELF container, section layout, symbol
table and relocation records - rather than linking and running it. The object
can be linked on a machine with an OpenRISC binutils toolchain.

## Linking notes

- The bare-metal image is a complete ELF executable - no external linker is
  involved. Object files from `-c` are meant for `or1k-elf-ld` (or
  `or1k-linux-musl-ld`) on a machine that has an OpenRISC toolchain.
- OpenRISC exception vectors live at `0x100`, `0x200`, ... (`0x700` is the
  illegal-instruction vector). This image is based at `0x100000` and does not
  install handlers.
- The emitter uses hardware `l.div`/`l.divu`. Cores without a divide unit
  trap on those; a `libgcc` (`__divsi3`) fallback would be needed there.
- Direct `l.j`/`l.jal` reach ±128 MB; the emitter checks the range.

## Not implemented yet

- Square root (no hardware instruction).
- SIMD, inline asm, TLS.
- In-process execution: there is no OpenRISC JIT path; the target is
  bare-metal/cross only.
- Filling delay slots instead of `l.nop`.
- Register allocation for double-precision FP wires (Flip-Flops and f32
  wires are coloured).

See [`target-roadmap.md`](target-roadmap.md) for the wider QEMU-architecture
plan.
