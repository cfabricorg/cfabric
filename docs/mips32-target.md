# MIPS32 target (`--arch=mips32`)

For the little-endian PlayStation 1 flavour (`--arch=ps1`, MIPS I, PS-X EXE)
see [`ps1-target.md`](ps1-target.md).

`--arch=mips32` compiles C to 32-bit big-endian MIPS machine code and writes
a bootable bare-metal ELF32 image for QEMU's `malta` machine:

```sh
./cfabric --bare-metal --arch=mips32 -o kernel.elf app.c
qemu-system-mips -M malta -display none \
                 -serial null -serial null -serial stdio -kernel kernel.elf
```

## Model

`src/arch/bitstream_mips32.c` is a linear-scan register-allocating emitter.
PnR (`src/ir/pnr.c`) colours integer Flip-Flops and wires into the callee-saved
file `$s0`-`$s7` (r16-r23) by live interval, spilling to frame slots when the
intervals overlap; `CF_NO_REGALLOC=1` restores spill-all for A/B comparison.
`$fp` (`$s8`, r30) is the frame pointer and slots hang below the
linkage/register-save area at 8-byte spacing. Local memory (64-bit objects,
VLAs) sits below the slots. `$sp` is the stack pointer with the O32 argument
area at `0($sp)`. The emitter saves the `$s` registers it uses in the
prologue and restores them in the epilogue. Single-precision values share the
same `$s` pool: Flip-Flops (and f32 wires, moved to/from the FPU with
`mtc1`/`mfc1`) take one register, doubles an even/odd pair. Double-precision
FP wires still spill because a wire home is a single register.

64-bit integers use the frontend's limb lowering (`ty_is_wide_int`): a value
is the address of an 8-byte object, and on this big-endian target the high word
comes first, matching the O32 register-pair convention.

## Delay slots

Branches, jumps and jump-register instructions on MIPS execute the following
instruction before transferring control. The emitter always fills the delay
slot with a `nop` today - correct, but a place to optimise later.

## ABI

The O32 ABI:

- `$a0`-`$a3` carry integer arguments; a 64-bit integer takes an even-aligned
  pair (high word in the lower-numbered register) or an 8-byte-aligned stack
  slot. Parameters start at `16($fp)` in the callee's frame (after the
  16-byte home area).
- Results are in `$v0` (`$v0`/`$v1` for 64-bit integers).
- `$s0`-`$s7` are callee saved; `$ra` holds the return address; the stack is
  8-byte aligned at calls.

## Bare-metal layout

`src/arch/bm_mips32.c` writes a big-endian ELF32 `EM_MIPS` image:

| Address | Contents |
| :--- | :--- |
| `0x80100000` | 256-byte boot stub: stack, FPU enable, data-arena zeroing, init + main, then a spin |
| `0x80100100` | Compiled code + string pool + data arena |
| `0xbf000900` | FPGA 16550 UART console (the third serial port) |
| `0x88000000` | Stack top (top of the 128 MB RAM window) |

The image starts at physical `0x100000`, clear of the argument/environment
block QEMU's malta bootloader writes at physical `0x2000`: `load_elf` maps
kseg0 program-header addresses down to physical memory, and a PT_LOAD that
overlaps the block makes QEMU refuse to boot with "Some ROM regions are
overlapping".

The malta FPGA UART is wired to the **third** serial port (`serial_hd(2)`),
so the console needs two placeholder serials:

```sh
qemu-system-mips -M malta -display none \
                 -serial null -serial null -serial stdio -kernel kernel.elf
```

(With plain `-nographic`, serial 0 - the PIIX4 ISA UART behind the PCI I/O
window - is on stdio instead.) The 16550 is memory mapped with a register
shift of 3: transmit at `0xbf000900`, line status at `0xbf000928`.

`putchar` polls the UART line-status register and writes the transmit
register; `exit`/`abort` spin. The image never powers the machine off, so the
test harness stops QEMU and collects the UART output.

## Testing

`tests/test_mips32_qemu.py` (`make test-mips32-qemu`) builds
`tests/mips32/probe.c` for MIPS32 and natively, boots the image under
`qemu-system-mips -M malta` and requires the outputs to be byte-identical
(72 lines). The probe covers arithmetic, control flow, dense switch tables,
bit counting, bulk struct copies, `__builtin_alloca`, 64-bit integers,
floating point and 6-argument calls; `tests/mips32/atomics.c` is a separate
13-line atomic probe.

`tests/test_mips32_object.py` (`make test-mips32-object`) compiles
`tests/mips32/object_main.c` with `-c`, assembles the startup stub and links
the image with `ld.lld -m elf32btsmip`, then runs it under QEMU.

Requirements:

- `qemu-system-mips` for the bare-metal runs.
- For the object test, an LLVM `clang` with the MIPS target (the Xcode clang
  has none) and `ld.lld`. The stub needs `-mno-abicalls -fno-pic`, otherwise
  clang assembles it as PIC `abicalls` code that expects a `$gp` the stub
  never sets up.

Both tests skip (77) when a tool is missing.

## Floating point

COP1 single/double arithmetic (`add`, `sub`, `mul`, `div`, `sqrt`, `abs`,
`neg`), conversions (`cvt.s/d.w`, `cvt.w.s/d`, `cvt.s.d`, `cvt.d.s`),
comparisons (`c.eq/lt/le`) and `floor.w`, plus `madd`/`msub`. FP arguments
use even registers from `f12` (doubles in pairs) and results `f0`/`f1`, with
further arguments on the stack. The boot stub enables the FPU
(`CP0 Status.CU1`).

## Atomics

The C11 atomic builtins (`__atomic_*`) are lowered to `ll`/`sc` retry loops for
32-bit objects, with `sync` barriers for acquire/release and fences.
`__atomic_load_n`, `__atomic_store_n`, fetch/op-fetch forms,
`__atomic_exchange_n` and `__atomic_compare_exchange_n` (updating the expected
value on failure) are covered. Only 32-bit atomic objects are supported; the
`ll`/`sc` reservation is word-granular.

## Object output

`-c` writes a big-endian ELF32 `EM_MIPS` relocatable object
(`src/arch/elf32_mips.c`) with REL relocations (the addend lives in the
instruction or data word) - `R_MIPS_HI16`/`R_MIPS_LO16` for `lui`/`addiu`
address pairs, `R_MIPS_26` for calls and local jumps, and `R_MIPS_32` for
jump-table entries and data - and one `.text.<name>` section per function for
`--gc-sections`. `tests/test_mips32_object.py` links it with `ld.lld -m
elf32btsmip` against a startup stub and runs the image under QEMU.

## Not implemented yet

- SIMD (MDMX/MSA), inline asm, TLS.
- In-process execution: there is no MIPS32 JIT path; the target is
  bare-metal/cross only.
- Register allocation for double-precision FP wires (Flip-Flops and f32
  wires are coloured).
- Filling delay slots instead of `nop`.

See [`target-roadmap.md`](target-roadmap.md) for the wider QEMU-architecture
plan.
