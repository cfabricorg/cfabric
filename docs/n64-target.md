# Nintendo 64 target (`--arch=n64`)

`--arch=n64` compiles C to 32-bit **big-endian MIPS** machine code for the
N64's R4300i and writes a **cartridge ROM** (`.z64`):

```sh
make n64-ipl3        # fetch libdragon's open-source IPL3 into build/n64
make n64-mandelbrot  # build build/n64/mandel.z64
```

or directly:

```sh
./cfabric --arch=n64 --n64-ipl3=<ipl3.z64> \
          -o build/n64/mandel.z64 examples/mandelbrot_n64.c
```

Load the resulting ROM in an N64 emulator (or on hardware through a
flashcart).  There is no run target on this machine because no N64 emulator is
installed here; `make n64-mandelbrot-run N64_EMU=<your emulator>` is available
if you have one on a supported host.

`--arch=n64` implies bare metal: there is no hosted C runtime, no in-process
JIT and no linker target.

![Mandelbrot](img/mandel_n64.png)

*ares running the example: the R4300i computes the image in Q4.12 fixed point
and the VI scans the 320x240 RGBA5551 framebuffer out.*

## Model

The N64 is a **MIPS R4300i** (MIPS III, 64-bit, big-endian) plus the RCP, so
this reuses the MIPS32 backend in its big-endian flavour:

- `mips1` instruction gating is on: the R4300i is MIPS III and has no SPECIAL2
  instructions, so `MUL` is lowered to `mult` + `mflo` and `CLZ` to a shift
  loop.
- The FPU (`COP1`) *is* available, unlike on the PS1, so floating point
  compiles normally.
- `ll`/`sc` atomics are available as well.
- O32 argument staging, register allocation, 64-bit integers, switch tables,
  block copies, `alloca` and variadic definitions are inherited from the
  MIPS32 backend.

There is no UART on the N64: `putchar` compiles to a no-op that returns 0, so
examples there should draw rather than print progress.

## ROM layout

`src/arch/bm_mips32.c` writes the ROM:

| Address | Contents |
| :--- | :--- |
| ROM `0x000000` | IPL3 bootcode image (`--n64-ipl3`), copied verbatim |
| next 256-byte boundary | minimal big-endian ELF32: one `PT_LOAD` at `0x80000400` |
| `0x80000400` | 256-byte boot stub (stack, FPU enable, data-arena zeroing, init + main, spin) |
| `0x80000500` | compiled code + string pool |
| after strings | global data arena (bss: IPL3 clears RDRAM, the stub zeroes it and the init core applies non-zero initializers) |
| `0x803FFFF0` | stack top (4 MB RDRAM) |
| `0x80200000` | 320x240 RGBA5551 framebuffer (KSEG1 alias `0xA0200000` for CPU writes) |
| `0xA4400000` | VI registers |

The ELF is what libdragon's IPL3 boots: it scans the ROM for an ELF, loads
every `PT_LOAD` segment and jumps to its entry point.  IPL3 ignores the ROM
header and its checksum, so the writer only has to preserve the IPL3 image and
place the ELF on a 256-byte boundary.  The image is padded to 1 MiB (no
commercial cartridge was smaller, and old loaders refuse sub-MiB ROMs).

## Emulators

libdragon's IPL3 is a *custom* bootcode.  Emulators that emulate the CIC
strictly and only accept Nintendo's IPL3 signatures show a black screen:

- **Project64 < 4.x** rejects custom IPL3 ROMs (and sub-MiB ROMs).  The
  `Luna` Project64 fork added libdragon compatibility; Project64 4.x should
  also boot them.
- **ares**, **mupen64plus / m64p** and **simple64** boot libdragon ROMs.
  ares is the most accurate and the recommended choice.
- Real hardware through a flashcart (EverDrive-64, SummerCart64, 64drive)
  works, since libdragon's IPL3 is signed for CIC 6102.

If a ROM shows a blank screen, try ares before assuming the build is wrong.

## IPL3

The cartridge bootcode is third-party.  `make n64-ipl3` clones
[libdragon](https://github.com/n64brew/libdragon) into `build/n64/libdragon`
and uses its prebuilt, signed `boot/bin/ipl3_prod.z64` (CIC-6102).  Nothing is
committed.  Rebuilding IPL3 from source needs libdragon's `mips64-elf`
toolchain:

```sh
cd build/n64/libdragon/boot && make      # needs mips64-elf-gcc
```

`ipl3_dev.z64` (same directory) logs through ISViewer and is useful when
bring-up fails on an emulator.

## VI setup

`examples/mandelbrot_n64.c` programs the VI for NTSC 320x240, 16-bit
RGBA5551, using libdragon's NTSC timing preset values:

| Register | Value | Meaning |
| :--- | :--- | :--- |
| `VI_CTRL` | `0x3202` | 16-bit, AA resample, pixel advance 3 |
| `VI_ORIGIN` | `0x00200000` | physical framebuffer address |
| `VI_WIDTH` | `320` | pixels per row |
| `VI_BURST` | `0x03E52239` | burst start/width, vsync/hsync widths |
| `VI_V_SYNC` | `0x20D` | 525 half-lines |
| `VI_H_SYNC` | `0x0C15` | horizontal total |
| `VI_H_SYNC_LEAP` | `0x0C150C15` | leap pattern |
| `VI_H_START` | `0x006C02EC` | x0 = 108, x1 = 748 |
| `VI_V_START` | `0x00230203` | y0 = 35, y1 = 515 |
| `VI_V_BURST` | `0x000E0204` | |
| `VI_X_SCALE` | `0x200` | 320 pixels across 640 output dots |
| `VI_Y_SCALE` | `0x400` | 240 lines across 480 half-lines |

The framebuffer is written through KSEG1 (`0xA0200000`) because the VI reads
RDRAM directly and does not snoop the CPU's data cache.

## Example

`examples/mandelbrot_n64.c` renders the 320x240 Mandelbrot in Q4.12 fixed
point straight into the framebuffer, then leaves the VI scanning it out.  The
palette is RGBA5551 (`rrrrr ggggg bbbbb a`).

## Testing

`tests/test_n64.py` (`make test-n64`) checks the cartridge layout (IPL3
preserved, 256-byte aligned ELF32, entry `0x80000400`, RWX `PT_LOAD` with bss
in `p_memsz`, stub stack/FPU setup), scans the example's code for MIPS III
incompatibilities with `llvm-mc`, and checks the missing-IPL3 and object-output
diagnostics plus that floating point is accepted.

CPU semantics are covered by the existing QEMU differential probes:
`tests/test_mips32_qemu.py` for big-endian MIPS and the `mipsel` coverage entry
for the MIPS-I lowerings.  The VI picture needs an N64 emulator.

## Not implemented yet

- RDP/RSP graphics microcode, audio, controllers (PIF/SI), CD/64DD, Expansion
  Pak support beyond using the extra RDRAM as stack space, TLS, inline asm.
- ISViewer / USB debug output (`putchar` is a no-op).
- A CIC-aware ROM header and checksum (not needed by libdragon's IPL3).
