# PlayStation 1 target (`--arch=ps1`)

`--arch=ps1` compiles C to 32-bit **little-endian MIPS I** machine code for the
PlayStation 1's R3000A and writes a **PS-X EXE**, the executable format the
PS1 BIOS loads:

```sh
./cfabric --arch=ps1 -o build/ps1/mandel.exe examples/mandelbrot_ps1.c
pcsx-redux -exe build/ps1/mandel.exe -run
```

`--arch=ps1` implies bare metal: there is no hosted C runtime, no in-process
JIT and no linker target.  `--target=mipsel-bare` builds the same little-endian
MIPS I code as an ELF for QEMU's `malta` board; it exists as the automated test
vehicle (see [Testing](#testing)).

![Mandelbrot](img/mandel_ps1.png)

*PCSX-Redux running the example: the R3000A computes each scanline in Q4.12
fixed point and the GPU displays it as a 320x240 NTSC image.*

## Model

The target is the MIPS32 backend (`src/arch/bitstream_mips32.c`) in its
little-endian MIPS I flavour:

- `emit32` writes instruction words in the target's byte order; every fixup
  patch reads and writes the same order.
- The R3000A has no SPECIAL2 instructions, so `MUL` is lowered to
  `mult` + `mflo` and `CLZ` to a short shift loop (the `clz` count for zero is
  32, so the IR's 64-bit leading-zero contract still holds).
- The R3000A has no `ll`/`sc` and no `sync`: atomics are rejected with a
  diagnostic.  There is a single CPU, but the C11 memory model is still not
  silently weakened.
- There is no COP1 floating-point unit (the GTE is COP2): runtime floating
  point is rejected with a diagnostic.  Constant-folded float expressions are
  fine because no FP instruction survives.
- Register allocation, delay slots (`nop`), 64-bit integers (frontend limb
  lowering), switch tables, block copies, `alloca` and variadic definitions are
  inherited from the MIPS32 backend.

## ABI

The O32 ABI, little-endian variant: `$a0`-`$a3` carry integer arguments (a
64-bit value takes an even-aligned pair; on this target the **low** word is in
the lower-numbered register), results in `$v0`/`$v1`, `$s0`-`$s7` callee saved,
`$sp` 8-byte aligned with the 16-byte argument home area at `0($sp)`, `$ra`
for return.  Parameters start at `16($fp)`.

## Image layout

`src/arch/bm_mips32.c` writes the PS-X EXE: a 2 KB header followed by the
payload.

| Address | Contents |
| :--- | :--- |
| file `0x000` | PS-X EXE header (entry/load `0x80010000`, stack `0x801FFFF0`, bss fields) |
| `0x80010000` | 256-byte boot stub: stack, data-arena zeroing, init + main, then a spin |
| `0x80010100` | compiled code + string pool |
| after strings | global data arena (bss: the loader and the stub zero it, the init core applies non-zero initializers) |
| `0x801FFFF0` | stack top (2 MB main RAM) |
| `0x1F801810` / `0x1F801814` | GPU GP0 / GP1 |
| `0x1F802080` | PCSX-Redux debug output byte port (`putchar`; line buffered) |

The PS-X EXE header stores the initial PC and GP, the load address, the file
size, the bss start/size and the initial stack.  The payload is copied as-is;
the BIOS does not relocate it.

## `putchar`

`putchar` writes one byte to PCSX-Redux's debug API port at `0x1F802080`.  That
region is only mapped once EXP2/DEV8 is expanded, so the boot stub programs
`SBUS_DEV8_CTRL` (`0x1F80101C`) exactly like Nugget's `crt0` before calling
`main`.  On real hardware the writes land in the expansion region and are
harmless.  PCSX-Redux logs a line at a time, so the example prints a dot and a
newline every 16 rows rather than a bare dot.

`exit`, `abort` and friends spin forever; `main()` returning also spins, which
keeps the GPU display alive.  The PCSX-Redux `pcsx_exit` API is not used.

## GPU

The GPU is a fixed-function 2D rasteriser with 1 MB of VRAM (1024x512 16-bit)
behind two memory-mapped ports:

- **GP0** (`0x1F801810`): rendering commands, VRAM uploads/downloads.
- **GP1** (`0x1F801814`): display control and GPU status.

`examples/mandelbrot_ps1.c` initialises the GPU for NTSC 320x240 15-bit direct
colour, clears VRAM with a fill rectangle, computes each scanline with Q4.12
fixed-point iteration on the CPU, and uploads it with a GP0 `A0h`
CPU-to-VRAM transfer (two 15-bit pixels per word).  The image is static: after
`main` returns the stub spins while the GPU keeps scanning VRAM out.

## Testing

`tests/test_ps1.py` (`make test-ps1`) checks the PS-X EXE header and stub, scans
the emitted Mandelbrot code for instructions the R3000A cannot execute (needs
`llvm-mc`), checks the floating-point and atomic diagnostics, and runs
`tests/mips32/probe.c` compiled with `--target=mipsel-bare` under
`qemu-system-mipsel -M malta`, comparing its output with a native build.  The
QEMU check skips when `qemu-system-mipsel` is not installed.

The coverage matrix also knows the little-endian flavour:

```sh
python3 tests/coverage/target_matrix.py --run mipsel
```

The GPU itself can only be checked in an emulator or on hardware;
PCSX-Redux with `-exe` is the reference used for the example.

## Not implemented yet

- Floating point (no COP1), atomics (no `ll`/`sc`), TLS, inline asm, SIMD.
- GPU DMA, linked-list packets, textures beyond direct uploads, and the GTE.
- CD-ROM, SPU, controller (SIO) and memory cards.
- A debugger / object output path for the PS1.
