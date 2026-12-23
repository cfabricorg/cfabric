# Sega Genesis / Mega Drive target (`--arch=genesis`)

`--arch=genesis` compiles C to **big-endian Motorola 68000** machine code for
the Genesis (Mega Drive) and writes a **cartridge ROM** (`.md` / `.gen`):

```sh
make genesis-mandelbrot   # build build/genesis/mandel.md
```

or directly:

```sh
./cfabric --arch=genesis -o build/genesis/mandel.md examples/mandelbrot_genesis.c
```

Load the resulting ROM in a Genesis emulator (MAME's `genesis` driver,
BlastEm, Kega Fusion, Gens/GS, ares, Exodus, mednafen) or on hardware through a
flashcart.  MAME is used for the captures below:

```sh
mame genesis -cart build/genesis/mandel.md
```

`--arch=genesis` implies bare metal: there is no hosted C runtime, no
in-process JIT and no linker target.  `--arch=megadrive` and
`--target=genesis` are aliases, and `-o name.md` / `-o name.gen` also selects
the Genesis writer.

![Mandelbrot](img/mandel_genesis.png)

*Rendered from the ROM's VDP state (VRAM, CRAM, plane A) by
`tests/test_genesis.py`, which executes the ROM on the host 68000 runner; an
emulator capture is welcome.*

## Model

The Genesis has a 7.6 MHz **Motorola 68000** (plus the Z80 for sound and the
VDP for video), so this reuses the existing 68000 backend:

- The instruction set is plain 68000 (no 68010/68020 extras).
- There is no FPU: floating point stays rejected like on the other 68000
  targets.
- `mul`/`div` are lowered to the software helpers (`mulu.w` partial products
  and a shift/subtract divider).
- There is no debug console: `putchar` compiles to a no-op that returns the
  character.

## ROM layout

`src/arch/bm_68k.c` writes the cartridge:

| ROM address | Contents |
| :--- | :--- |
| `0x000000` | 68000 vector table: initial stack `0x00FFFFF0`, reset PC `0x000220`, every exception vector `0x000200` |
| `0x000100` | SEGA header (`SEGA MEGA DRIVE`, ROM/RAM ranges, region `JUE`, checksum at `0x18E`) |
| `0x000200` | exception spin handler (`bra.s -2`) |
| `0x000220` | startup stub |
| `0x000220 + stub` | compiled code + string pool |
| ... | padded to 1 MiB (0x100000) |

The stack lives at the top of the 64 KB work RAM (`0x00FF0000` -
`0x00FFFFFF`) and the image is copied to `0x00FF0000`.

### Booting into RAM

Cartridge ROM is read-only, so the stub copies the whole image (stub, code,
strings) into work RAM at `0x00FF0000`, zeroes the data arena that follows it,
and jumps into the copy.  Everything after that runs from RAM with the normal
PC-relative addressing, exactly like the other 68000 targets.  The image
(including globals) must fit in work RAM below the stack: the writer rejects
images over 48 KiB with a diagnostic.

## VDP setup

`examples/mandelbrot_genesis.c` uses the VDP in H40 mode (320x224, the
standard Genesis resolution) as a bitmap made of tiles:

| Register | Value | Meaning |
| :--- | :--- | :--- |
| `0x00` | `0x04` | no HV latch, no H interrupt |
| `0x01` | `0x74` | mode 5, display on, vblank interrupt |
| `0x02` | `0x30` | plane A at VRAM `0xC000` |
| `0x04` | `0x07` | plane B at VRAM `0xE000` |
| `0x05` | `0x78` | sprite attribute table at `0xF000` |
| `0x0C` | `0x01` | H40 (320 pixels), no interlace, no shadow/highlight |
| `0x0F` | `0x02` | VRAM auto-increment 2 |
| `0x10` | `0x01` | plane size 64x32 (40 visible cells per row) |

The data port is `0xC00000` and the control port `0xC00004`.  Each 8x8 tile
is 32 bytes of chunky 4bpp pixels - one nibble per pixel, high nibble first -
and the example computes every pixel of a 320x224 image once, writes tiles
0..1119 to VRAM in order, then fills plane A with tile references.  The VDP
keeps scanning the image out afterwards.  H40 is used because it fills the
standard 320-dot frame: in H32 (256 pixels) emulators that render the whole
line show the picture offset with a wide left border.

The palette (CRAM) is 16 entries in `0x0BGR` format (`----BBB-GGG-RRR-`).

![Colour bars in MAME](img/genesis_hello.png)

*`examples/genesis_hello.c` running in MAME's Genesis driver.*

## Example

`examples/mandelbrot_genesis.c` renders the Mandelbrot set in Q4.12 fixed
point (the 68000 has no FPU).  The tilemap and display are set up first, so
the picture appears tile by tile as it is computed rather than after a long
black screen.  `examples/genesis_hello.c` is a minimal colour-bar bring-up
ROM for isolating boot or VDP problems.

## Testing

`tests/test_genesis.py` (`make test-genesis`) checks the cartridge structure
(vector table, SEGA header, checksum, 1 MiB padding, RAM copy stub), then runs
the ROMs on the host 68000 runner (`tests/backends/68k/m68k_run.c`), which
models the VDP ports well enough to capture VRAM/CRAM.  The dumped state is
rendered back into pixels to verify the colour bars, the Mandelbrot interior
and palette, and that initialized and zero-initialized globals survive the
ROM-to-RAM copy.  No Genesis emulator is needed for the tests.

## Not implemented yet

- Z80 sound CPU, YM2612 FM and PSG audio.
- Sprite, window and scrolling layers, VDP DMA, H interrupt effects.
- Controllers, SRAM saves, 32X / Sega CD.
- A debug console (`putchar` is a no-op).
