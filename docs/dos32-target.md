# 32-bit MS-DOS protected-mode target

`cfabric --target=i386-dos` (also `--arch=i386-dos`, `--arch=i686-dos`,
`--target=i686-dos`, or `--os=dos --arch=i386|i686`) compiles the IA-32 C
subset to a compact **MS-DOS MZ `.EXE` that runs in 32-bit protected mode**
without DPMI, CWSDPMI, VCPI or any external protected-mode host. It targets
DOSBox classic 0.74-3 and real-mode DOS systems with a 386 or newer CPU.

The target uses the existing IA-32 emitter (`src/arch/bitstream_x86.c`) in
ILP32 mode: 32-bit `int`, `long`, pointers and `size_t`; 64-bit integers are
lowered to two 32-bit limbs. The MZ writer and real-mode startup stub live in
`src/arch/bm_x86.c` and `src/arch/dos32_stub.asm`, assembled into
`src/arch/dos32_stub.inc` by `tools/gen_dos32_stub.py`.

```sh
./cfabric --target=i386-dos -o hello.exe hello.c
./cfabric --target=i386-dos -o build/gb/GBDOS.EXE examples/c/gameboy/gb_dos.c
./cfabric --target=i386-dos -o build/dos32/MANDEL.EXE examples/mandelbrot_dos32.c

make gb-dos                     # build build/gb/GBDOS.EXE
make dos32-mandelbrot           # build build/dos32/MANDEL.EXE
make dos32-mandelbrot-run       # build and launch the native VGA Mandelbrot demo
make test-dos32-dosbox          # DOSBox smoke + front-end tests
```

`--os=dos` and `--target=i386-dos` select a flat compact image with no ELF,
PE or hosted runtime layer. The default output is `a.exe` when `-o` is omitted.

## Why direct protected mode?

DOSBox classic 0.74-3 on Apple Silicon is built without a DPMI host: calling
`INT 2Fh AX=1687h` reports no DPMI server. Real-mode DOSBox does, however,
permit the 386 startup sequence directly, including `LGDT`, `CR0.PE` and ring-0
segment loads. The target therefore performs the mode switch itself:

1. the MZ loader enters at `load_segment:0000` in real mode;
2. the stub derives `load_linear = CS << 4`, patches each GDT descriptor base
   to `load_linear`, and installs the GDT with `LGDT`;
3. it sets `CR0.PE`, then far-jumps through selector `0x08` to a 32-bit
   trampoline at image offset `0x700`;
4. the trampoline loads a flat 4 GiB data selector `0x10` into
   `DS/ES/SS/FS/GS`, sets `ESP` to the protected-mode stack, runs the optional
   global initializer core, and calls `main`;
5. on return it clears `CR0.PE`, switches to the 16-bit protected code
   selector `0x18` at offset `0x740`, far-jumps back to real mode, re-enables
   interrupts, restores VGA text mode `03h` via `INT 10h`, optionally prints the
   program's output buffer with `INT 21h AH=09h`, and terminates with
   `INT 21h AH=4Ch` (`AL` = `main`'s return value).

No DOS or BIOS interrupt is executed while in protected mode. Selector bases
equal the load linear address, so every compiled absolute reference is patched
by the IA-32 emitter to an offset in the image layout:

```text
offset        contents
0x0000        real-mode MZ loader and exit routine
0x0400        GDTR (limit 39) and load_linear
0x0420        GDT: null, code32 (0x08), data32 (0x10),
              code16 (0x18), data16 (0x20)
0x0480        boot-info block (see below)
0x0580        ROM filename buffer (64 bytes, default "GAME.GB")
0x05C0        PSP segment / file handle scratch
0x05C4-06EF   real-mode stub stack area (SP starts at 0x06F0, grows down)
0x0700        32-bit protected-mode entry trampoline
0x0740        16/32-bit protected-mode return trampoline
0x0780        compiled IA-32 code
...           string pool (16-byte aligned)
...           global data arena (16-byte aligned)
...           reserved 64 KiB ROM window
...           32 KiB protected-mode stack
```

The MZ header has `e_cparhdr=2`, `e_cs=e_ip=0`, `e_ss=0`, `e_sp=0x06F0`,
`e_lfarlc=0x1C`, no relocations (`e_crlc=0`), and `e_minalloc` covers the ROM
window and protected-mode stack beyond the loaded module (`e_maxalloc=0xFFFF`).
The writer rejects images whose total footprint plus stack exceeds conventional
DOS memory (`0x90000`).

## Boot-info block

Programs compiled for this target can read fixed offsets directly because all
segment bases are `load_linear`; a C cast such as
`(volatile unsigned char *)0x4C0` addresses image offset `0x4C0`.

| Offset | Size | Meaning |
| --- | --- | --- |
| `0x0480` (`+0`) | 4 | `load_linear` (`CS << 4`) |
| `0x0484` (`+4`) | 4 | ROM window offset relative to `load_linear` |
| `0x0488` (`+8`) | 4 | ROM size loaded by the stub (0 if absent/too large) |
| `0x048C` (`+12`) | 4 | initial protected-mode stack top |
| `0x0490` (`+16`) | 4 | optional initializer core entry (0 if none) |
| `0x0494` (`+20`) | 4 | `main` entry address (image offset) |
| `0x0498` (`+24`) | 4 | `main` return value |
| `0x049C` (`+28`) | 4 | PSP offset relative to `load_linear` |
| `0x04A0` (`+32`) | 1 | ROM load status: 0 ok, 1 open failed, 2 read failed, 3 too large |
| `0x04C0` (`+64`) | 192 | output buffer for `INT 21h AH=09h` (`$`-terminated) |

The stub parses the first token of the PSP command line as the ROM filename
(default `GAME.GB`), opens it and copies up to 65,520 bytes into the reserved
64 KiB ROM window while still in real mode. A missing or invalid ROM file does
**not** abort the program: `INFO_STATUS` is set and `main` can decide what to
do. Generic DOS32 programs need no ROM file at all; the Game Boy front end
reports an invalid ROM through the output buffer.

Before switching to protected mode, the stub sets VGA mode `13h` via
`INT 10h`; the exit path restores text mode `03h`. Protected-mode code can
serve the VGA framebuffer at linear `0xA0000` through the load-relative
pointer `0xA0000 - load_linear`, and can talk to the keyboard controller
through ports `0x60`/`0x64` or other I/O ports with the compiler's `io_inb()`
and `io_outb()` builtins.

## Native VGA Mandelbrot demo

`examples/mandelbrot_dos32.c` is a direct 32-bit protected-mode Mandelbrot
demo for DOSBox, with no Game Boy emulation involved:

```sh
make dos32-mandelbrot-run
# or manually:
make dos32-mandelbrot
dosbox -c "mount c $(pwd)/build/dos32" -c "c:" \
       -c "MANDEL.EXE hold" -c "exit" -exit
```

The stub-selected video mode is mode 13h (320x200x256 linear at `0xA0000`).
The demo:

- computes 320x200 pixels with 32-bit Q8.8 fixed point (`1.0 = 256`) and up to
  48 iterations over `cx = -560 + x*760/width`, `cy = -280 + y*560/height`;
- clears the 320x200 buffer to black after waiting for vertical retrace;
- programs a 6-bit DAC palette (index 0 black, indices 1-255 stepping through
  blue/cyan/green/yellow/red) through ports `0x3C8`/`0x3C9`;
- polls the keyboard controller ports when `hold` is present and remains on
  screen until `Esc`;
- reads the 64,000 VGA bytes back and prints `fb=0x<fnv1a64>` on exit (the
  real-mode exit path restores text mode before printing).

Without `hold` it renders, prints the hash and exits immediately for
non-interactive use. In this environment the full 320x200/48-iteration demo
takes about 2 seconds of guest execution (about 5 seconds wall including
DOSBox startup). The generic stub's ROM-file attempt is harmless here: the
demo ignores the boot ROM block and reads its own `hold` token from the PSP
command line.

Compile-time overrides `-DMANDEL_WIDTH=...`, `-DMANDEL_HEIGHT=...` and
`-DMANDEL_MAX_ITER=...` are used by the test suite to check a reduced-size
render as well as the full default build against a byte-exact host model.

## Game Boy front end in DOSBox

`examples/c/gameboy/gb_dos.c` includes `gb_core.c` with
`GB_CORE_NO_ROM_STORE` so the 1 MiB host ROM buffer used by the Wasm front end
is compiled out; the roughly 320 KiB (330 KB) front-end image plus the reserved 64 KiB
ROM window and 32 KiB stack fits in conventional DOS memory.

Build the emulator and a ROM (note the lowercase `.gb` output path, which
triggers 32 KiB ROM padding in the Game Boy target):

```sh
./cfabric --target=i386-dos -o build/gb/GBDOS.EXE examples/c/gameboy/gb_dos.c
./cfabric --arch=gb -o build/gb/mandel.gb examples/mandelbrot_gb.c
# DOSBox sees the lowercase host name as MANDEL.GB:
dosbox -c "mount c build/gb" -c "c:" \
       -c "GBDOS.EXE MANDEL.GB 20 > OUT.TXT" -c "exit"
```

The front end reads the ROM pointer/size from the boot-info block, attaches it
to `gb_core.c`, switches VGA from mode 13h to **Mode X** through the VGA ports,
and runs frame-at-a-time:

- **Video (Mode X page flipping)**: unchained 320x200x256 planar VGA, four
  planes, with two 16,000-byte pages at plane offsets `0x0000` and `0x4000`.
  Mode X stores each pixel's 8-bit color index in plane `x & 3` at plane
  address `y*80 + (x >> 2)`. The 160x144 Game Boy framebuffer is centered at
  `(80, 28)`; DMG shades `0..3` map directly to DAC entries `0..3` through
  ports `0x3C8`/`0x3C9`.
- **Dirty double buffering**: the front end builds a packed 2-bit target
  screen and keeps one packed shadow per page (`s_shadow[2][16000]`). On each
  update it compares only the regions that can change after initialization
  (the top 28 progress-border rows and the centered 144x40-byte Game Boy
  rows), expands changed pixels into the four Mode X planes, and writes only
  those pixels into the hidden back page. If anything changed, the CRTC start
  address (`0x0C`/`0x0D`) is flipped during vertical retrace (`0x3DA` bit 3).
  Static images perform zero VGA writes and no page flips, and animated
  frames never rewrite the displayed page, eliminating tearing and flicker.
- **LCD-off progress display**: while the Game Boy LCD is off
  (`io[0x40] & 0x80 == 0`), the front end skips the center blit and draws
  `FRAMES nnnnnn` plus a progress bar in the top border, updated every 16
  frames. The bar is calibrated to the 21,286-frame LCD-on point of
  `mandel_gb.gb`. This makes the long Mandelbrot setup visibly alive instead
  of a blank screen; the display switches to the real framebuffer when the ROM
  enables the LCD.
- **Turbo / frame skip**: when the LCD is off, per-frame center video updates
  are skipped automatically (the progress border still refreshes every 16
  frames). Holding `Tab` skips all per-frame video updates temporarily; the
  `fast` argument skips them for the entire run; `render N` redraws the LCD
  only every Nth frame (the final frame is still flushed before exit).
- **Keyboard**: port `0x64`/`0x60` scancodes map arrows to the D-pad, `Z` to A,
  `X` to B, `Shift` to Select and `Enter` to Start; `Tab` holds turbo; `Esc`
  stops early.
- **Arguments**: `GBDOS.EXE [ROM] [frames] [hold] [fast] [render N] [vga]`.
  The first token is the ROM filename (default `GAME.GB`). Optional tokens
  after it can appear in any order: a frame count `N` (`0` runs until `Esc`,
  default 120), `hold` (keep running/displaying until `Esc` after the budget),
  `fast`, `render N` (the number must follow `render`), and `vga`.
- **Output**: after returning to real mode the stub prints
  `hash=0x<gb_state_hash> fb=0x<fnv1a64(framebuffer)> frames=<n>` from the
  `0x04C0` buffer. The state and framebuffer hashes match the native `gb_cli`
  for the same ROM and frame count. With `vga`, the program also reads back the
  visible CRTC start address and all four planes from the VGA aperture, checks
  them against the front-page shadow, and appends ` vga=ok` (or ` vga=BAD`,
  with exit status 2).

```sh
# Compile-time default frame budget (default 120):
./cfabric --target=i386-dos -DGB_DOS_DEFAULT_FRAMES=10 \
          -o build/gb/GBDOS.EXE examples/c/gameboy/gb_dos.c
```

The Mandelbrot ROM enables the LCD (`LCDC=0x91`) only on frame 21,286; on
DOSBox classic's interpreter core (the Homebrew Apple Silicon build has no
dynamic core) each frame costs roughly 0.25-0.3 s, so the first visible image
arrives after about 1.5-1.8 hours. The progress counter/bar shows that the
emulation is advancing. The test suite uses 10 frames for byte-for-byte parity
plus `dmg-acid2` at 10 frames for a non-blank framebuffer check. On x86 hosts
with DOSBox's dynamic core, or under DOSBox-X/Staging, emulation is
substantially faster.

## Limitations

- The IA-32 emitter currently lowers integer operations, 64-bit wide
  integers, port I/O and memory operations; x87 floating-point lowering
  (`OP_X87` and float/double ops) is not implemented on this target yet.
- There is no hosted DOS C runtime appended to DOS32 programs yet: libc calls
  from normal C sources are not provided. The 8086 real-mode target has the
  embedded `dos_rt.c` runtime; DOS32 programs can use the boot-info block and
  port I/O directly, as the two in-tree front ends do.
- No DPMI environment, far pointers/huge model, DOS memory manager, or
  file/network APIs beyond what the real-mode stub does before the switch.
- The flat code/data selectors are ring-0 4 GiB segments, matching the
  single-address-space bare-metal IA-32 design.
- The ROM window is capped at 64 KiB (65,520 bytes); larger ROMs report load
  status 3 and are ignored by the Game Boy front end.

## Tests

`make test-dos32-dosbox` runs `tests/backends/dos32/test_dos32_dosbox.py`
(skips with 77 if DOSBox or a host C compiler is absent). It checks the MZ
header layout, two protected-mode smoke programs (output-buffer writes and
64-bit integer/global/recursive code), and the native VGA Mandelbrot demo at
reduced and full 320x200 resolutions against a byte-exact host model. It also
compiles `gb_dos.c` and compares Mandelbrot and `dmg-acid2` state and
framebuffer hashes against native `gb_cli`, including Mode X front-page/plane
verification (`vga=ok`), the default `GAME.GB` ROM filename and frame budget,
`render N` frame skipping, and `fast` mode. Use `make test-dos32` as the
aggregate alias.

## See also

- [`docs/dos-8086-target.md`](dos-8086-target.md) — 16-bit real-mode
  `.COM`/`.EXE` target with the embedded DOS C runtime.
- [`docs/architecture.md`](architecture.md) — compiler pipeline and target
  backends.
