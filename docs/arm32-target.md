# ARM 32-bit (AArch32) target

`cfabric --bare-metal --arch=arm32` compiles the integer C subset to
**A32 (ARM-mode) machine code** for ARMv7-A, using the **AAPCS32** calling
convention. Aliases: `--arch=arm`, `--arch=armv7`, `--arch=aarch32`,
`--target=arm32-bare`.

> Remaining ARM32 work and the wider QEMU-architecture plan are tracked in
> [`target-roadmap.md`](target-roadmap.md).

This milestone lowers the integer C subset (including 64-bit integers,
inline switch tables, `__builtin_alloca`, bulk struct copies, and
`popcount`/`clz`/`ctz`) plus single- and double-precision floating point
(VFPv3-D16), emits bootable ELF32 images and ELF32 relocatable objects, and is
verified against the host compiler's output under QEMU. NEON/SIMD and the
in-process A32 JIT are not implemented yet.

## Building and running

```sh
make
./cfabric --bare-metal --arch=arm32 -o cos_arm32.elf examples/c/cos_kernel_arm32.c
qemu-system-arm -M virt -cpu cortex-a15 -m 128M -nographic -semihosting \
                -kernel cos_arm32.elf
```

`qemu-system-arm` is the only external tool needed; the test skips when it is
not installed. `cortex-a15` is used because it implements the ARMv7-A
`SDIV`/`UDIV` instructions the backend emits.

## Image layout

`cf_bm_arm32_write_elf()` writes an ELF32 `ET_EXEC` (`EM_ARM`,
`EF_ARM_EABI_VER5`) with one `PT_LOAD` segment at `0x40010000` (QEMU's ARM
`virt` RAM base). The segment contains, in order:

| Address | Contents |
| --- | --- |
| `0x40010000` | startup stub: `sp = 0x48000000`, VFP enable (CPACR + FPEXC), optional call to the global initializer core, call to `main`/`kmain`, ARM semihosting `SYS_EXIT` |
| after the stub | compiled code (all cores) |
| after the code | string literal pool |
| after strings | zero-initialised global/static data arena |

The startup stub uses ARM semihosting for shutdown, so QEMU must be run with
`-semihosting`. The PL011 UART at `0x09000000` is the console for `putchar`.

## Calling convention (AAPGCS32)

- Arguments 0-3 in `r0`-`r3`, further arguments on the stack in order; the
  stack stays 8-byte aligned at public interfaces.
- Return value in `r0`.
- `r4`-`r11` are callee-saved; `r12` (ip) is scratch.
- In the backend, `r4` is the frame pointer, `r0`-`r3`/`r12` are expression
  scratch, and `r13`/`r14`/`r15` are `sp`/`lr`/`pc`.
- Plain `char` is unsigned, as the AAPCS requires.

## Frame layout

After `push {r4, lr}` and `mov r4, sp`:

| Offset | Meaning |
| --- | --- |
| `+8 + 4*k(r4)` | incoming stack argument `k` (arguments 4 and up) |
| `+4(r4)` | return address |
| `0(r4)` | saved caller `r4` |
| `-4*(slot+1)(r4)` | spilled local / expression slot |
| bottom of frame | `OP_STACK_ADDR` local memory |

## Code generation notes

- **Instructions:** A32 only (every instruction 4 bytes). Thumb-2 is a later
  `--density` milestone.
- **Constants:** `MOVW`/`MOVT` for arbitrary 32-bit values, `MOV`/`MVN` with a
  rotated 8-bit immediate when possible.
- **Addresses:** string, global and core addresses use an inline literal:
  `ldr r0, [pc, #4]; add r0, pc, r0; b .+8; .word delta`. The delta is
  independent of the load address, so the image is position independent.
- **Division:** hardware `SDIV`/`UDIV` (ARMv7-A with the integer divide
  extension, as on `cortex-a15`); remainders are `a - (a / b) * b`.
- **64-bit integers:** the frontend represents a `long long` as the address of
  an 8-byte object and lowers arithmetic into 32-bit limb operations. The
  backend follows AAPCS32 for wide arguments (an even-aligned `r0:r1`/`r2:r3`
  pair, else an 8-byte-aligned stack slot) and returns them in `r0:r1`; a wide
  call result is written into the destination object and its address becomes
  the call wire's value. A subscript whose index is a 64-bit integer uses the
  index's low word (the address is only the pair's location); conversions
  between 64-bit integers and floating point are done by halves, and `u64`
  to `f32` rounds once (round-to-odd at 53 bits above 2^53) so a value on an
  `f32` midpoint does not double-round.
- **Branches:** `B`/`Bcc` with a 24-bit signed offset (±32 MB), patched after
  each core is emitted.
- **Calls:** `BL` for direct calls, `BLX` for indirect calls, with argument
  staging in registers + stack.
- **Bulk copies:** `OP_MEM_BLOCK` lowers to a byte loop (`ldrb`/`strb` with
  post-increment addressing).
- **Floating point:** VFPv3-D16 (`fadd`/`fsub`/`fmul`/`fdiv`, `fneg`, `fabs`,
  `fsqrt`, `vcmp` + `vmrs APSR_nzcv`, `vcvt` between int and f32/f64, and
  f32↔f64). Scratch is `d0`-`d3` (`s0`/`s2`/`s4`/`s6` for singles). AAPCS32
  passes named FP arguments in `s0`-`s15` (a double takes an even-aligned
  pair) and returns in `s0`/`d0`. Variadic calls follow the AAPCS32 base
  standard instead: every argument, floating point included, travels in
  `r0-r3`/stack, the callee saves `r0-r3` contiguously with the caller's stack
  arguments, and `va_list` is a pointer into that area (`va_arg` of a double
  or 64-bit integer aligns up to 8). A variadic callee receives its named FP
  parameters through the core bank too. Thumb (`--density`) follows the same
  convention.
- **Dense `switch`:** a PC-relative jump table (`add r1, pc, r0, lsl #2;
  ldr r1, [r1, #8]; add pc, pc, r1`) whose entries are patched per core.
- **Register allocation:** the A32 emitter is linearly scanned into the
  callee-saved registers `r5`-`r8`, `r10` and `r11` (`r9` is the platform
  register and stays reserved), with `r4` as the frame pointer. The registers
  used are pushed above `r4` in the prologue and popped in the epilogue.
  `CF_NO_REGALLOC=1` restores spill-all. The Thumb (`--density`) emitter runs
  the same pass into `r5`-`r7` (16-bit `PUSH`/`POP` cannot reach `r8`-`r11`).
- **VFP allocation:** single-precision Flip-Flops take `s16`-`s31` and doubles
  take the even pairs (`d8`-`d15`), tracked as a pair so a float cannot land in
  a double's odd half. The prologue `vpush`es the used range and the epilogue
  `vpop`s it. FP wires are coloured from whatever VFP register the Flip-Flops
  left free (all of `s16`-`s31` are callee-saved, so call-crossing wires are
  safe).

## Testing

```sh
make test-arm32          # encoder diff + QEMU differential probe + object link
python3 tests/test_arm32_enc.py    # A32/VFP encoders vs clang's assembler
python3 tests/test_arm32_qemu.py   # probe.c under qemu-system-arm
python3 tests/test_arm32_object.py # -c object, ld.lld link, run under QEMU
```

`tests/test_arm32_enc.py` compares every encoder helper against
`clang --target=armv7-none-eabi -mcpu=cortex-a15`. `tests/test_arm32_qemu.py`
builds `tests/arm32/probe.c` twice - once with CFabric into a bare-metal ELF,
once with the host compiler - boots the ELF under `qemu-system-arm` and
requires byte-identical output.

## Thumb-2 density (`--density`)

`--density` selects the Thumb-2 emitter (`src/arch/bitstream_arm32_thumb.c`),
which compiles the whole image in Thumb state (T32) instead of ARM state
(A32). Thumb is a **separate instruction state**, not a compressed subset like
RVC, so this is a parallel emitter rather than a flag on the A32 one. Because
every core is Thumb, interworking stays trivial: direct calls are plain `BL`,
returns are `pop {..., pc}` with the saved LR's bit 0 set, and function/label
addresses are tagged with bit 0 for `bx`/`blx`. The ELF entry point is
`0x40010001` and the startup stub is emitted in Thumb as well.

The T32 emitter covers the same subset as A32: integers including 64-bit
values, switch tables, bulk copies, `alloca`, the bit intrinsics, the VFP
floating point, variadic definitions and 32-bit atomics. Flip-Flops and wires
are register-allocated into `r5`-`r7` (16-bit `PUSH`/`POP` cannot reach
`r8`-`r11`); when the saved word count is odd the frame absorbs the extra word
so `sp` stays 8-byte aligned at calls. FP Flip-Flops and wires share the same
`s16`-`s31` VFP pool as A32 and are saved with `vpush`/`vpop`.

The VFP encodings are identical in A32 and T32 state, so the A32 encoders are
reused; the only difference is that Thumb stores a 32-bit instruction's first
(most-significant) halfword at the lower address, which `Arm32Buf.t32` makes
`arm32_emit` honour. Two places needed a wide Thumb encoding the 16-bit forms
cannot express: `pop` of `lr` in the variadic epilogue (`thumb_pop_w`) and the
high-register `cmp` of the atomic compare-exchange (`thumb_alu_w`).

Encodings live in `src/arch/arm32_thumb_enc.[ch]` and are diff-tested against
clang's Thumb assembler (`tests/test_arm32_thumb_enc.py`, 82/82); the emitter
is verified by the coverage matrix, which runs all 50 `tests/programs/`
entries under QEMU and compares stdout with the host reference.

Density is currently modest: the 1452-byte Thumb kernel example is 3.5%
smaller than its 1504-byte A32 build, while the wide-integer-heavy probe is
larger. Further gains need more aggressive 16-bit selection (positive-offset
slot addressing so the 16-bit load/store forms apply, shorter address
materialisation) - the emitter is correct but not yet tuned for size.

## Object output and linking

`cfabric --arch=arm32 -c -o main.o main.c` writes an ELF32 `ET_REL` object
(`EM_ARM`, `EF_ARM_EABI_VER5`) with one executable section per function,
`.data`/`.bss`/`.rodata`, a symbol table and per-function `.rel.text.*`
sections. It links with an ordinary ARM ELF linker:

```sh
clang --target=armv7-none-eabi -mcpu=cortex-a15 -c startup.s -o startup.o
ld.lld -m armelf -T image.ld startup.o main.o -o image.elf
```

Relocations emitted: `R_ARM_ABS32` (address literals and data pointers),
`R_ARM_CALL` (core and extern calls), and the object also tolerates
`R_ARM_JUMP24`/`R_ARM_MOVW_ABS_NC`/`R_ARM_MOVT_ABS`/`R_ARM_V4BX`/`R_ARM_REL32`
when linking pre-built ARM objects. The same set is implemented by the
in-tree linker's ARM target (`src/link/link_targets.c`).
