# PPC32 target (`--arch=ppc32`)

`--arch=ppc32` compiles C to 32-bit big-endian PowerPC machine code and writes
a bootable bare-metal ELF32 image for QEMU's `bamboo` machine (PPC440EP):

```sh
./cfabric --bare-metal --arch=ppc32 -o kernel.elf app.c
qemu-system-ppc -M bamboo -nographic -kernel kernel.elf
```

## Model

`src/arch/bitstream_ppc32.c` is a linear-scan register-allocating emitter.
PnR (`src/ir/pnr.c`) colours integer Flip-Flops and wires into the
callee-saved `r14`-`r30` by live interval, spilling to frame slots when
intervals overlap (`CF_NO_REGALLOC=1` restores spill-all). `r31` is the frame
pointer and slots hang below the linkage/register-save area at 8-byte
spacing; the used callee-saved registers are saved above them. Floating-point
Flip-Flops are coloured into the callee-saved `f14`-`f31` (single FPRs, so a
double needs no pair) and so are FP wires, except values whose frame slot the
emitter uses as multi-word scratch (`CONST`, `FFLOOR`, conversions and FP
memory stores). Spilled integer constants are rematerialised at each use
instead of round-tripping through a slot. Local memory (64-bit objects, VLAs) sits
below the slots. `r1` is the stack pointer with
the standard back chain at `0(r1)`.

64-bit integers use the frontend's limb lowering (`ty_is_wide_int`): a value
is the address of an 8-byte object laid out low word first, so the emitter
only widens at ABI boundaries. Because every access is a 32-bit word load or
store, the convention works unchanged on a big-endian target.

## ABI

The 32-bit PowerPC ELF ABI:

- `r3`-`r10` carry integer arguments; a 64-bit integer takes an even-aligned
  register pair or an 8-byte-aligned stack slot. Parameters start at
  `8(r1)` in the callee's frame.
- Results are in `r3` (`r3`/`r4` for 64-bit integers).
- `r14`-`r31` are callee saved; `sp` is 16-byte aligned at calls, with the
  caller's back chain at `0(r1)`.

## Bare-metal layout

`src/arch/bm_ppc32.c` writes a big-endian ELF32 `EM_PPC` image:

| Address | Contents |
| :--- | :--- |
| `0x01000000` | 256-byte boot stub: stack, data-arena zeroing, init + main, then a spin |
| `0x01000100` | Compiled code + string pool + data arena |
| `0xef600300` | NS16550A UART console |
| `0x08000000` | Stack top (top of the 128 MB RAM window) |

`putchar` writes the UART; `exit`/`abort` spin. The image never powers the
machine off, so the test harness stops QEMU and collects the UART output.

## Testing

`tests/test_ppc32_qemu.py` (also `make test-ppc32-qemu`) builds
`tests/ppc32/probe.c` for PPC32 and natively, boots the image under
`qemu-system-ppc -M bamboo` and requires the outputs to be byte-identical
(44 lines, compiled with `-DCF_NO_FP`). The probe covers the integer subset,
64-bit integers, dense switch tables, bulk struct copies, `__builtin_alloca`
and `popcount`/`clz`/`ctz`.

## Floating point

FPR arithmetic uses the classic FPU (`fadd`, `fsub`, `fmul`, `fdiv`, `fneg`,
`fabs`, `fsqrt`, `fcfid`, `fctiwz`, `fmadd`/`fnmsub`, `fcmpu`) with the
single-precision forms for `float`; FP arguments use `f1`-`f8` and results
`f1`, with further arguments on the stack. The boot stub enables `MSR[FP]`.
The 8-byte wide-integer object follows the target's word order (high word
first on big-endian), so it aliases a native `double` in a union.

## Atomics

The C11 atomic builtins (`__atomic_*`) are lowered to `lwarx`/`stwcx.` retry
loops for 32-bit objects, with `lwsync`/`sync` barriers for acquire/release
and fences. `__atomic_load_n`, `__atomic_store_n`, fetch/op-fetch forms,
`__atomic_exchange_n` and `__atomic_compare_exchange_n` (updating the expected
value on failure) are covered. Only 32-bit atomic objects are supported; the
`lwarx` reservation is word-granular.

## Object output

`-c` writes a big-endian ELF32 `EM_PPC` relocatable object
(`src/arch/elf32_ppc.c`) with RELA relocations - `R_PPC_ADDR16_HA`/`R_PPC_ADDR16_LO`
for address pairs, `R_PPC_REL24` for calls and `R_PPC_ADDR32` for data - and
one `.text.<name>` section per function for `--gc-sections`. The 16-bit
relocations are applied to the immediate halfword, as the PowerPC ELF ABI
specifies. `tests/test_ppc32_object.py` links it with `ld.lld` against a
startup stub and runs the image under QEMU.

## Not implemented yet

- AltiVec / SPE SIMD, inline asm, TLS.
- In-process execution: there is no PPC32 JIT path; the target is
  bare-metal/cross only.
- Register allocation for floating-point wires (FP Flip-Flops are coloured).

See [`target-roadmap.md`](target-roadmap.md) for the wider QEMU-architecture
plan.
