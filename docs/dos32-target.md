# MS-DOS on IA-32

`cfabric --target=i386-dos` writes a relocation-free DOS MZ executable.
It accepts freestanding C and subsets of TypeScript and V. The aliases
`--arch=i386-dos`, `--arch=i686-dos`, `--target=i686-dos` and
`--os=dos --arch=i386|i686` select the same target. The default file is
`a.exe`.

```sh
./cfabric --target=i386-dos --stats -o hello.exe examples/ts/hello.ts
./cfabric --target=i386-dos -o build/gb/GBDOS.EXE examples/c/gameboy/gb_dos.c
./cfabric --target=i386-dos -o build/dos32/MANDEL.EXE examples/mandelbrot_dos32.c

make test-console-images
make gb-dos
make dos32-mandelbrot
```

## TypeScript and console output

Save the following as `hi.ts` and run `cfabric --os=dos --target=i386-dos hi.ts`.

```ts
console.log("Hello World");
```

The MZ image uses **60 bytes** padded to a full 512-byte page. DOS reads a 32-byte header and
loads 14 bytes of code followed by 14 bytes of text. The 512-byte stack
is a memory allocation only. This is the entire load module in NASM syntax.

```asm
bits 16
org 0
    push cs
    pop ds
    mov dx, message
    mov ah, 9
    int 0x21
    mov ax, 0x4c00
    int 0x21
message: db "Hello World", 13, 10, '$'
```

The compiler checks the live operations in the entry function. If they
only write constant strings or bytes and return a constant status, it
combines the output into one write and stays in real mode. A single byte
uses DOS function 02h. Strings containing a dollar sign or NUL use
function 40h with a byte count. Exit alone takes two instructions.
This path requires no initializer, hosted runtime, mode switch or x87.
It also handles C calls to `puts` and `putchar` with unused results.

Use `--stats` to separate code, text and header sizes for direct output.
`make test-console-images` compares the complete bytes and counts the
instructions. For the slightly longer `Hello, world!` in
`examples/ts/hello.ts` the sizes are as follows.

| Target and format | Instructions | Code | Text | Header | File |
| --- | ---: | ---: | ---: | ---: | ---: |
| i386 DOS MZ or 8086 MZ | 7 | 14 | 16 | 32 | 62 |
| 8086 DOS COM | 5 | 12 | 16 | 0 | 28 |
| Z80 CP/M COM | 5 | 12 | 16 | 0 | 28 |

`--arch=8086` and `--arch=z80` (CP/M) accept TypeScript programs that
reduce to this form. Use `-o hello.com` for headerless output.
The IA-32 target also supports typed functions, numeric and boolean
operations and control flow. Numeric code uses the x87 FPU.
`console.log` accepts ASCII literals and expressions folded to ASCII without
embedded NULs. Features requiring hosted helpers, such as JSON or dynamic
number formatting, produce a diagnostic naming the helper.

## V and console output

V uses the same direct console path for a literal `println`:

```sh
./cfabric --target=i386-dos hi.v
```

```v
fn main() {
    println("Hello World")
}
```

This also produces a 60-byte MZ image padded to 512 bytes. Runtime-free functions, arithmetic and
control flow use the protected-mode backend below. The V target platform is
`msdos`; `i386`, `x32`, `little_endian` and `freestanding` are true, while
`x64`, `big_endian` and `posix` are false. Hosted helpers are unavailable:
for example, printing an integer currently requires `printf` and produces a
diagnostic. Use `println` with a string literal.

## Protected-mode programs

For other programs the IA-32 backend uses ILP32 with 32-bit pointers,
`int`, `long` and `size_t`. A 64-bit integer occupies two 32-bit words.
The executable needs a 386 or later CPU in a DOS environment that permits
a direct switch to protected mode. It requires no DPMI or VCPI host.

1. DOS enters at the load segment with `IP = 0`. The loader initializes
   the boot block, saves the PSP address and patches the GDT bases to
   the load segment's linear address.
2. Any explicitly selected real-mode services run. The loader disables
   interrupts, loads the GDT, sets `CR0.PE` and jumps to selector `08h`.
3. The 32-bit entry loads the data selectors, sets `ESP`, runs the optional
   initializer, and calls `main`. The writer replaces long zero-filled
   tails with a short `rep stosb` initializer and reserves their space in RAM.
4. The return path switches to a 16-bit code selector, clears `CR0.PE`,
   far-jumps to real mode and restores the DOS stack. It restores the
   video mode if requested, writes buffered output and exits through
   `INT 21h` function 4Ch with the low byte of the return value.

The two modes share a 32 KiB stack. The MZ header requests just the
extra paragraphs required for the image, any file window, and stack.
The writer rejects footprints above `0x90000` bytes. Small programs fit
below the boot block at `0x480`. Larger code starts after the block
and optional filename. Code and string addresses are patched after layout.

No DOS interrupts run in protected mode. The compiler links each used
`puts` or `putchar` wrapper once. The wrappers take their argument in
`EAX` and append to the 192-byte boot buffer. `puts` adds CRLF. On
overflow the wrapper returns -1 and the bytes that fit are printed at exit.
Direct real-mode writes bypass this buffer.

The assembler source is `src/arch/dos32_stub.asm`. Run
`python3 tools/gen_dos32_stub.py` with NASM installed to regenerate both
DOS targets' embedded fragments. Normal builds use the checked-in bytes.

## Opt-in DOS services

A graphics program requests mode 13h with the first pragma below.
Programs that also need a file before switching modes add the second,
substituting their own default path.

```c
#pragma cf dos vga13
#pragma cf dos preload "DATA.BIN"
```

These requests are independent. Ordinary programs never change the video
mode, open a startup file or reserve a file window. VGA programs can
address the framebuffer at `0xA0000 - load_linear`. The loader saves the
current BIOS video mode and restores it on exit.

Preload accepts one default path of 1 to 63 bytes. The first command-line
token overrides it and may contain quoted spaces. The loader reserves
64 KiB after the image and reads up to 65,520 bytes plus one byte for
overflow detection. Errors are returned in the boot block so `main`
can decide how to handle a missing, empty or oversized file.
The Mandelbrot demo requests only VGA. The Game Boy front end requests
both services and supplies its own default filename.

## Boot-info block

Programs compiled for this target can read fixed offsets directly because all
segment bases are `load_linear`. A C cast such as
`(volatile unsigned char *)0x4C0` addresses image offset `0x4C0`.

| Offset | Size | Meaning |
| --- | --- | --- |
| `0x0480` (`+0`) | 4 | `load_linear` (`CS << 4`) |
| `0x0484` (`+4`) | 4 | Preload window offset, zero if disabled |
| `0x0488` (`+8`) | 4 | File size in bytes, zero if absent or too large |
| `0x048C` (`+12`) | 4 | initial protected-mode stack top |
| `0x0490` (`+16`) | 4 | optional initializer core entry (0 if none) |
| `0x0494` (`+20`) | 4 | `main` entry address (image offset) |
| `0x0498` (`+24`) | 4 | `main` return value |
| `0x049C` (`+28`) | 4 | PSP offset relative to `load_linear` |
| `0x04A0` (`+32`) | 1 | Preload status (0 disabled or OK, 1 open failed, 2 empty or read failed, 3 too large) |
| `0x04A4` (`+36`) | 4 | bytes buffered for stdout (`INT 21h AH=40h`) |
| `0x04C0` (`+64`) | 192 | Output buffer. A zero count selects a bounded scan for a legacy `$` terminator |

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
DOSBox startup). The demo reads its own `hold` token from the PSP command line.

Compile-time overrides `-DMANDEL_WIDTH=...`, `-DMANDEL_HEIGHT=...` and
`-DMANDEL_MAX_ITER=...` are used by the test suite to check a reduced-size
render as well as the full default build against a byte-exact host model.

## Game Boy front end in DOSBox

`examples/c/gameboy/gb_dos.c` includes `gb_core.c` with
`GB_CORE_NO_ROM_STORE` so the 1 MiB host ROM buffer used by the Wasm front end
is compiled out. The front end, its zero-filled globals, 64 KiB preload
window and 32 KiB stack fit in conventional DOS memory.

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

- The IA-32 target offers `puts` and `putchar`, boot information and
  direct port I/O. For formatted output, file APIs and allocation in C,
  see the [8086 runtime](dos-8086-target.md).
- No DPMI environment, far pointers/huge model, DOS memory manager, or
  file/network APIs beyond what the real-mode stub does before the switch.
- The flat code/data selectors are ring-0 4 GiB segments, matching the
  single-address-space bare-metal IA-32 design.
- The ROM window is capped at 64 KiB (65,520 bytes); larger ROMs report load
  status 3 and are ignored by the Game Boy front end.

## Tests

`make test-console-images` checks sizes and runs console cases with the
Z80 test runner and a QEMU DOS interrupt harness. The QEMU checks also
cover the boot block, zero initialization, DOS arguments, file-open failure,
64-bit arithmetic and the VGA Mandelbrot framebuffer hash. QEMU execution
is skipped when QEMU or NASM is unavailable.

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
