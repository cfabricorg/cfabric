# Sega Saturn target (`--arch=saturn`)

> **Status: experimental, not yet verified on Saturn hardware or a full
> Saturn emulator.**  The SH-2 backend is tested under QEMU and the generated
> boot images pass structural checks, but booting one through a real Saturn
> BIOS has not been confirmed yet.  In Ymir the BIOS accepts the disc as a
> Saturn disc but has been observed to remain on the Sega logo/licence
> screen instead of handing over to the compiled program.  Treat the Saturn
> target as bring-up work rather than a working platform for now.

`--arch=saturn` compiles C to **big-endian Hitachi SuperH SH-2** machine code
for the Saturn and writes a **CD image** (`.iso`, MODE1/2048) or, with a `.ss`
extension, a **boot ROM cartridge**:

```sh
make saturn-mandelbrot   # build build/saturn/mandel.iso and mandel.ss
```

or directly:

```sh
./cfabric --arch=saturn -o build/saturn/mandel.iso examples/mandelbrot_saturn.c
./cfabric --arch=saturn -o build/saturn/mandel.ss  examples/mandelbrot_saturn.c
```

Load the `.iso` in a Saturn emulator such as Ymir (which also accepts
CHD/CCD/CUE/MDS images - convert the ISO with its tools if you prefer one of
those), or the `.ss` as a bootable ROM cart in Mednafen / RetroArch's
beetle-saturn / Yaba Sanshiro.  A Saturn BIOS image is required by every
Saturn emulator; it is not part of this project.

`--arch=saturn` implies bare metal: there is no hosted C runtime, no
in-process JIT and no linker target.  `--target=saturn` and
`--target=sh2-saturn` are aliases; `-o name.iso` selects the disc image and
`-o name.ss` the ROM cartridge.  `--arch=sh2` (alias `--arch=sh`) emits a
plain SH ELF instead, which is what the test suite runs under QEMU.

## Model

The Saturn has two 28.6 MHz **SH-2** (SH7604) CPUs (plus the 68000 for sound,
VDP1 for sprites/polygons and VDP2 for backgrounds).  The SH-2 is a 32-bit
big-endian RISC:

- 16 general registers, 16-bit fixed-length instructions.
- Branches have **delay slots**; the emitter fills them with `nop`.
- There is a 32x32->64-bit hardware multiplier (`mul.l`, `dmuls.l`,
  `dmulu.l`), but **no divide instruction**: `/` and `%` call a runtime helper
  built on a restoring shift/subtract loop.
- There is no FPU on the SH7604: floating point is not implemented yet.
- 32-bit integers are native; `long long` is lowered to limb pairs.
- There is no debug console: `putchar` compiles to a no-op that returns the
  character on the Saturn.  For the plain SH ELF it becomes a Linux
  `write(1, &c, 1)` so test probes can print under QEMU.

## Calling convention

The emitter defines its own simple convention (the target has no hosted
runtime):

| Item | Location |
| :--- | :--- |
| Arguments | caller's stack, pushed right to left |
| Return value | `R0` |
| Frame pointer | `R14` |
| Stack pointer | `R15` |
| Scratch | `R0`-`R4` |

Every function saves `R14` and `PR` and allocates a frame; frame slots are
addressed from `R14`, so `__builtin_alloca` can move `R15` freely.

## Boot layout

`src/arch/bm_sh2.c` builds the initial program (IP), and either a disc image
or a ROM cartridge around it.  The Saturn boot ROM checks for `SEGA` at
offset 0, copies the IP to work RAM and runs it; on the disc path it lands at
`0x06002000`, runs the security code at +0x100, then the AIP at +0x1000.
The compiled program lives in the AIP, and the first file of the ISO9660 root
is a small stub that jumps back to the AIP, covering both possible hand-over
addresses.  This boot path is modelled on the documented Saturn disc layout,
but has not been confirmed end-to-end on a real BIOS.

| IP offset | Contents |
| :--- | :--- |
| `0x0000` | System ID (`SEGA SEGASATURN`, maker, product, area codes, title) |
| `0x00E0` | IP size (`0x8000`), AIP address, stack, 1st-read address/size |
| `0x0100` | Security code area (see below) |
| `0x0E00` | Area code group |
| `0x1000` | AIP |

**Disc image (`.iso`, MODE1/2048)** - the format Ymir and other CD-based
emulators load:

| Sector | Contents |
| :--- | :--- |
| 0-15 | IP, with the program and startup stub in the AIP at `0x06003000` |
| 16 | ISO9660 primary volume descriptor |
| 17 | Volume descriptor set terminator |
| 18, 19 | L/M path tables |
| 20 | Root directory (`.`, `..`, `0.BIN;1`) |
| 21 | 16-byte stub that jumps back to the AIP |

The AIP startup stub sets the stack to `0x060F0000`, calls the compiled
entry point and spins.  The IP's 1st-read address/size describe the stub.

**ROM cartridge (`.ss`)**: the IP at `0x06010000` with the program directly
in the AIP at `0x06011000`, padded to a power-of-two ROM of at least 128 KiB.

### Security code

Sega's security code lives in the IP at `+0x100` and is checked by a real
boot ROM.  It is copyrighted and is not part of CFabric.  By default the area
holds a two-instruction branch to the AIP, which lenient loaders accept.  To
boot on a real BIOS, pass an IP.BIN you own - or a Saturn disc image, from
which the system area is extracted (2048-byte ISO or 2352-byte raw sectors) -
and its security/area blocks and area symbols are spliced in:

```sh
./cfabric --arch=saturn --saturn-ipbin=IP.BIN -o build/saturn/mandel.iso examples/mandelbrot_saturn.c
./cfabric --arch=saturn --saturn-ipbin=game.bin -o build/saturn/mandel.iso examples/mandelbrot_saturn.c
```

## VDP2 setup

`examples/mandelbrot_saturn.c` uses VDP2's NBG0 as a 512x256 8-bit bitmap
(only the left 320x224 dots are visible):

| Register | Offset | Value | Meaning |
| :--- | :--- | :--- | :--- |
| `TVMD` | `0x00` | `0x8000` | display on (bit 15), 320x224, non-interlaced (0 while filling VRAM) |
| `RAMCTL` | `0x0E` | `0x0200` | VRAM partition |
| `CYCA0L..CYCB1U` | `0x10` | `4444 4444 ffff ffff 4444 4444 cfff ffff` | VRAM cycle patterns |
| `BGON` | `0x20` | `0x0001` | NBG0 on |
| `CHCTLA` | `0x28` | `0x0012` | NBG0 256 colours, bitmap, 512x256 |
| `BMPNA` | `0x2C` | `0x0000` | palette number 0 |
| `MPABN0` | `0x40` | `0x0000` | bitmap base = VRAM 0 |
| `ZMXIN0/ZMYIN0` | `0x78` | `0x0001` | coordinate increment 1.0 |
| `PRINA` | `0xF8` | `0x0007` | NBG0 priority 7 |

The register values follow the VDP2 manual's full-screen NBG0 bitmap
example.  The bitmap lives at `0x25E00000` (one byte per dot, 512 bytes per
row), the palette at `0x25F00000` (`0bBBBBBGGGGGRRRRR`), and the registers at
`0x25F80000` - the cache-through mirror of the VDP area, as in Sega's
examples.  The example fills the screen with a solid colour first and then
writes the picture dot by dot, so the set appears progressively.

## Testing

- `tests/test_sh2_qemu.py` (`make test-sh2-qemu`) compiles
  `tests/sh2/probe.c` to a plain SH ELF and runs it under QEMU's `qemu-sh4eb`
  user-mode emulator, diffing its output against the same source compiled by
  the host compiler.  This covers the instruction selection, arithmetic,
  shifts, division helpers, calls, 64-bit integers and `alloca` on real SH
  semantics.
- `tests/test_saturn.py` (`make test-saturn`) builds the Mandelbrot disc image
  and ROM cartridge and checks the boot structure: system ID, IP size and
  start address, the startup stub, the SH-2 prologue at the AIP entry, the
  ISO9660 volume descriptors and the image sizes.  It also runs the SH-2
  bitmap renderer under QEMU and compares the result with the host build.

These tests do **not** cover a full Saturn boot.  There is no automated or
reproducible real-emulator test yet: Ymir has only been tried manually, where
the BIOS reaches the logo/licence screen but does not start the program.  A
real Saturn, Mednafen, RetroArch or any other Saturn emulator has not been
tested.  Emulator/BIOS testing still needs to be done before the target can
be considered usable.

## Not implemented yet

- Floating point (the SH7604 has no FPU).
- The second SH-2, the sound 68000/SCSP, VDP1 sprites and VDP2 rotation.
- Interrupts (VBR setup), CD-ROM booting, controllers, saves.
- A debug console (`putchar` is a no-op).
