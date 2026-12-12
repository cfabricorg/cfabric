# ARM 32-bit (AArch32) target

`cfabric --bare-metal --arch=arm32` compiles the integer C subset to
**A32 (ARM-mode) machine code** for ARMv7-A, using the **AAPCS32** calling
convention. Aliases: `--arch=arm`, `--arch=armv7`, `--arch=aarch32`,
`--target=arm32-bare`.

This milestone lowers the integer C subset (including 64-bit integers,
inline switch tables, `__builtin_alloca`, bulk struct copies, and
`popcount`/`clz`/`ctz`) plus single- and double-precision floating point
(VFPv3-D16), emits a bootable ELF32 image and is verified against the host
compiler's output under QEMU. NEON/SIMD, variadic floating-point arguments,
atomics, inline asm, object output and the in-process A32 JIT are not
implemented yet.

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
  the call wire's value.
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
  pair) and returns in `s0`/`d0`. Variadic FP arguments are rejected.
- **Dense `switch`:** a PC-relative jump table (`add r1, pc, r0, lsl #2;
  ldr r1, [r1, #8]; add pc, pc, r1`) whose entries are patched per core.
- **Register allocation:** the first milestone spills every local to a frame
  slot (the same simple model as the 68000 and PDP-11 backends). A real
  register allocation is a later step.

## Testing

```sh
make test-arm32          # encoder diff + QEMU differential probe
python3 tests/test_arm32_enc.py   # A32 encoders vs clang's assembler
python3 tests/test_arm32_qemu.py  # probe.c under qemu-system-arm
```

`tests/test_arm32_enc.py` compares every encoder helper against
`clang --target=armv7-none-eabi -mcpu=cortex-a15`. `tests/test_arm32_qemu.py`
builds `tests/arm32/probe.c` twice - once with CFabric into a bare-metal ELF,
once with the host compiler - boots the ELF under `qemu-system-arm` and
requires byte-identical output.
