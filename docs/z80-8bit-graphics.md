# 8-Bit Computer Hardware Graphics Reference

Overview of classic 8-bit computer graphics hardware, focusing on Z80-based machines supported by `cfabric --arch=z80` as well as contemporary 6502/6809 systems for comparison.

## Summary Comparison

| System | CPU | Video Chip | Text Modes | Bitmap / Graphics Modes | Palette / Colors | Hardware Sprites |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **ZX Spectrum 48K** | Z80 | ULA | 32×24 (software) | 256×192 (1-bit + 32×24 attributes) | 15 colors (7×2 brightness + black); 2 per 8×8 cell | None |
| **MSX1** | Z80 | TI TMS9918A VDP | 40×24, 32×24 | 256×192 (Screen 2), 64×48 (Screen 3) | 15 colors + transparent | 32 sprites (4/scanline) |
| **MSX2** | Z80 | Yamaha V9938 | 80×24, 40×24 | 256×212 (SCREEN 5), 512×212 (SCREEN 6/7), 256×212 (SCREEN 8) | 512 colors; 16 on screen in SCREEN 5 | 32 sprites (mode 2) |
| **Game Boy (DMG)** | Sharp SM83 | DMG PPU | 20×18 tiles (32×32 BG map) | 160×144 (2bpp 8×8 tiles; 252-tile 144×112 bitmap) | 4 shades of green (10+ via 2×2 Bayer dither) | 40 sprites (10/scanline) |
| **Amstrad CPC** | Z80 | Motorola 6845 CRTC + Gate Array | 20×25, 40×25, 80×25 | Mode 0: 160×200 (16c)<br>Mode 1: 320×200 (4c)<br>Mode 2: 640×200 (2c) | 27-color hardware palette | None |
| **Commodore 64** | 6510 | MOS VIC-II | 40×25 | 320×200 (2c/cell), 160×200 (4c/cell) | 16 fixed colors | 8 hardware sprites |
| **Atari 8-bit** | 6502 | ANTIC + CTIA/GTIA | 40×24, 20×24, 20×12 | Up to 320×192 (2c), 160×192 (4c), 80×192 (16c) | Up to 256 colors (GTIA: 16 hues × 16 lum) | 4 players + 4 missiles |
| **Apple II** | 6502 | Discrete TTL | 40×24 | Lo-Res: 40×48 (16c)<br>Hi-Res: 280×192 (6c NTSC artifact) | 16 (Lo-Res) / 6 (Hi-Res) | None |

---

## Z80 Target Details for CFabric

### 1. ZX Spectrum 48K (`.sna` via `cfabric --arch=z80 -o out.sna`)
- **Bitmap VRAM (`0x4000`–`0x57FF`, 6,144 bytes)**: 256×192 1-bit pixels arranged in three 64-line screen thirds. For pixel `(x, y)`:
  - `addr = 0x4000 + (third << 11) + (line << 8) + (char_row << 5) + (x >> 3)`
  - `bit = 0x80 >> (x & 7)`
- **Attribute RAM (`0x5800`–`0x5AFF`, 768 bytes)**: 32×24 cells, 1 byte per 8×8 pixel block:
  - Bits `0..2`: INK (foreground)
  - Bits `3..5`: PAPER (background)
  - Bit `6`: BRIGHT
  - Bit `7`: FLASH
- **Example**: [examples/mandelbrot_spectrum.c](file:///Users/lasarux/ai/projects/compilers/cfabric/examples/mandelbrot_spectrum.c)

### 2. MSX1 / TI TMS9918A VDP (`.rom` via `cfabric --arch=z80 -o out.rom`)
- **I/O Ports**:
  - `0x98`: VRAM data read/write (auto-increments internal 14-bit VDP address)
  - `0x99`: VDP control/register write (write low byte, then `(high & 0x3F) | 0x40` for VRAM write; or `val`, `0x80 | reg` for register write)
- **Graphics 2 (`SCREEN 2`, 256×192)**:
  - `R#0 = 0x02` (`M3=1`), `R#1 = 0xA2` (blanked during VRAM fill) → `0xE2` (display ON)
  - `R#2 = 0x06` → Name Table at `0x1800–0x1AFF` (`32×24` tiles, `0..255` × 3 banks)
  - `R#3 = 0xFF` → Color Table at `0x2000–0x37FF` (`6,144` bytes, `(fg << 4) | bg` per 8×1 line)
  - `R#4 = 0x03` → Pattern Generator Table at `0x0000–0x17FF` (`6,144` bytes, `3 × 256 × 8` bytes)
  - `R#7 = 0x01` → Backdrop = black
- **Example**: [examples/mandelbrot_msx.c](file:///Users/lasarux/ai/projects/compilers/cfabric/examples/mandelbrot_msx.c)

### 2b. MSX2 / Yamaha V9938 (`--msx2`, `.rom` or `.dsk`)
- **VDP ports**: `0x98` VRAM data, `0x99` address/register, `0x9A` palette data, `0x9B` indirect register.
- **SCREEN 5 (GRAPHIC 4)**: 256×212, 16 colours, 4 bits per pixel, 128 KB VRAM.
  - Bitmap base is set by R#2 (default `0x0000`).
  - Address of a pixel: `y * 128 + x / 2`; the high nibble is even `x`, the low nibble odd `x`.
  - Mode bits: R#0 bits 3-1 = `011`, R#1 bits 4-3 = `00`. R#1 bit 6 enables the display and R#9 bit 7 selects 212 lines.
  - R#14 holds address bits A16-A14 for VRAM access.
- **Palette**: set R#16 to the palette index, then write two bytes to `0x9A` per colour: `(R << 4) | B`, then `G`. R#16 auto-increments.
- **Cartridge `.rom`**: 16 KB at `0x4000`, `"AB"` header, `INIT = 0x400A`, stub `DI; LD SP,0xF380; CALL main; HALT`, code at `0x4012`.
- **MSX-DOS `.dsk`**: 720 KB FAT12 image (80 tracks × 2 heads × 9 sectors × 512 bytes) containing `MANDEL.COM`, loaded at `0x0100` by MSX-DOS.
- **Example**: [examples/mandelbrot_msx2.c](file:///home/lasarux/git/cfabric/examples/mandelbrot_msx2.c). The README screenshot is a MAME capture of the `.rom`.

### 3. CP/M ASCII (`.com` via `cfabric --arch=z80 -o out.com`)
- CP/M starts at `ORG 0x0100` and supplies the return address. The compiler
  puts `main` first, preceded only by a call to the initializer when needed.
- Constant output uses BDOS function 9 for strings and function 2 for
  single bytes or strings containing `$`. For example,
  `./cfabric --arch=z80 -o hello.com examples/ts/hello.ts` emits 28 bytes.
  The five instructions are `ld de, message`, `ld c, 9`, `call 5`,
  `ld hl, 0` and `ret`. The message includes CRLF and a final `$`.
  See [console image measurements](dos32-target.md#typescript-and-console-output).
- **Example**: [examples/mandelbrot_z80.c](file:///Users/lasarux/ai/projects/compilers/cfabric/examples/mandelbrot_z80.c) (72×23 Q4.6 fixed-point Mandelbrot)

---

## Writing, Building & Running Z80 Apps

### Data Model & C Subset
- **Types**: `int` and pointers are 16-bit; `char` is 8-bit.
- **Supported ops**: 16-bit integer arithmetic (`+`, `-`, `*`, `/`, `%`, shifts, bitwise ops), signed/unsigned comparisons, loops, recursion, and 8/16-bit memory-mapped pointers (`volatile unsigned char *`).
- **Built-in intrinsics** (declare in C without a header):
  - `int putchar(int c);` — console output: CP/M/MSX-DOS BDOS (`LD E, L; LD C, 2; CALL 0x0005`), the CPC firmware `TXT_OUTPUT` (`&BB5A`) under `--cpc`, or the MSX BIOS `CHPUT` (`&00A2`) in MSX cartridge output
  - `void outp(int port, int val);` — Z80 I/O port write (`OUT (C), A`)

### Output Formats (Selected by `-o` Extension)
| Extension | Target | Load / Entry Address |
| :--- | :--- | :--- |
| `.com` | CP/M binary | `0x0100` (optional initializer call, then `main` and `RET`) |
| `.sna` | ZX Spectrum 48K snapshot | `0x8000` (48 KB RAM `0x4000–0xFFFF`, `SP=0xFF00`) |
| `.sna` with `--cpc` | Amstrad CPC 464/664 CPCEMU snapshot | `0x4000` (stub; code at `0x4010`, `SP=0xBFF0`) |
| `.dsk` | Amstrad CPC 664 / 464+DDI-1 AMSDOS disk | `0x4000` (stub; code at `0x4010`, `SP=0xBFF0`) |
| `.dsk` with `--msx2` | MSX-DOS FAT12 disk with `MANDEL.COM` | `0x0100` (CP/M-style startup, `SP` from MSX-DOS) |
| `.rom` | MSX1/MSX2 16 KB cartridge ROM | `0x4012` (`"AB"` header and `INIT=0x400A` at `0x4000`, `DI` + `CALL main` + `HALT`) |
| `.gb` | Nintendo Game Boy 32 KB ROM | `0x015D` (Nintendo logo + checksums at `0x0100–0x014F`, `SP=0xDFFF`) |

### Building & Running the Mandelbrot Examples
```sh
# Build all three Z80 binaries into build/z80/
make z80-mandelbrot

# 1. CP/M ASCII (via built-in Z80+BDOS runner or cpmsim)
cc -O2 tests/backends/z80/z80_bdos_run.c -o build/z80/z80_bdos_run
./build/z80/z80_bdos_run build/z80/mandel_cpm.com

# 2. ZX Spectrum 48K (256x192 monochrome)
zesarux --noconfig --machine 48k --snap build/z80/mandel_spectrum.sna

# 3. MSX1 Graphics 2 (256x192)
openmsx -machine C-BIOS_MSX1 -cart build/z80/mandel_msx.rom

# 4. MSX2 SCREEN 5 (256x212x16): cartridge and MSX-DOS disk
make msx2-mandelbrot
mame canonv25 -cart1 build/msx2/mandel_msx2.rom
# Or boot MSX-DOS with the disk in a drive and run MANDEL

# 5. Amstrad CPC 464/664 (Mode 1, 320x200x4): disk and snapshot
make cpc-mandelbrot
# CPC 664 (AMSDOS/BASIC): RUN"MANDEL
mame cpc664 -flop1 build/cpc/mandel_cpc.dsk
# CPC 464/664 snapshot
mame cpc464 -snapshot build/cpc/mandel_cpc.sna
```

MAME needs the Amstrad system ROMs (`cpc464.zip` / `cpc664.zip`) in its rompath; they are not part of CFabric.

---

## 4. Game Boy (Sharp SM83 / LR35902) Mode (`--arch=gb` / `--arch=sm83`)

Although the Game Boy CPU (**Sharp SM83 / LR35902**) is Z80/8080-derived, it is not binary-compatible with Zilog Z80. Passing `--arch=gb`, `--arch=sm83`, or `--arch=z80 -o out.gb` switches the Z80 backend (`z80_is_gb = 1`) into SM83 mode:

### SM83 ISA & Codegen Differences
- **HRAM Frame Pointer (`$FF80/$FF81`) instead of `IX`**: SM83 has no `IX`/`IY` index registers (`0xDD`/`0xFD` are illegal). Function prologues push the caller's `$FF80/$FF81` frame pointer, allocate `frame_bytes` with `ADD SP, s8` (`0xE8`), and store `LD HL, SP+0` (`0xF8 0x00`) into `$FF80/$FF81`. Slot accesses use `LDH A, ($80)`/`ADC A, 0` + `LDI A, (HL)` (`0x2A`) / `LDI (HL), A` (`0x22`), with `z80_load_slot_de` preserving `HL` via `PUSH HL` / `POP HL`.
- **Replaced Z80-only instructions**:
  - `EX DE, HL` (`0xEB` hangs on SM83) → 6-byte register swap through `A`
  - `SBC HL, DE` (`0xED 0x52`) → `LD A, L ; SUB E ; LD L, A ; LD A, H ; SBC A, D ; LD H, A`
  - `z80_prepare_cmp`: preserves `C` (16-bit borrow) while computing `Z = (HL == 0)` via `H | L` and `SCF`
  - `OP_MUX` / `OP_MUX_CMP_IMM`: patches relative `JR` offsets dynamically since SM83 slot loads alter `Z` and exceed 6 bytes
  - `OP_CMP` / `OP_MUX_CMP_IMM`: maps unsigned `CC_LO/LS/HI/HS` to `CC_LT/LE/GT/GE` after skipping the `0x80` sign-bit flip
  - `putchar(c)`: writes to Game Boy Serial (`SB = $FF01`, `SC = $FF02 = 0x81`)
- **`.gb` ROM Header (`src/arch/bm_z80.c`)**: Emits a 32 KB ROM with `NOP; JP 0x0150` at `$0100`, the 48-byte Nintendo logo (`$0104–$0133`), header checksum (`$014D`), global checksum (`$014E–$014F`), and startup stub (`DI; LD SP, $DFFF; CALL init/main; HALT`).

### DMG PPU Mandelbrot (`examples/mandelbrot_gb.c`)
- Turns off LCD (`LCDC = 0x00` at `$FF40`) for unrestricted VRAM access, sets `BGP = 0xE4`, and maps **252 unique 2bpp 8×8 tiles** (`0..251` at `$8000–$8FBF`) centered in the `32×32` `$9800` tilemap (`144×112` pixels, border filled with solid dark tile `255`).
- Computes `Q4.6` (`1.0 = 64`, `max_iter = 24`) with vertical symmetry and **2×2 Bayer ordered dithering** over the 4 hardware shades, then enables `LCDC = 0x91`.

### Building & Running in CFabric's Built-in Game Boy Emulator
```sh
make gb-mandelbrot
./build/gb/gb_cli --rom build/gb/mandel_gb.gb --frames 25000 --ppm build/gb/mandel_gb.ppm
```

### 5. Amstrad CPC 464/664 (`.dsk` / `.sna` via `--cpc`)
- **Video hardware**: a Motorola 6845 CRTC generates the character/raster addresses; an Amstrad **Gate Array** turns them into pixels and owns the mode and palette. There are no sprites and no scrolling registers in the usual sense.
- **Screen RAM**: 16 KB at `&C000–&FFFF`, sitting underneath the BASIC/AMSDOS upper ROM. Disable the upper ROM before writing pixels (Gate Array command `0x89` selects Mode 1, upper ROM off, lower ROM on). Writes to a ROM-enabled area still reach the RAM underneath on a real CPC, but reads return ROM, so disabling it is the safe, conventional choice.
- **Modes**:
  | Mode | Resolution | Colours | Bytes per pixel group |
  | :--- | :--- | :--- | :--- |
  | 0 | 160×200 | 16 | 2 pixels per byte |
  | 1 | 320×200 | 4 | 4 pixels per byte |
  | 2 | 640×200 | 2 | 8 pixels per byte |
- **Address layout** (the part that surprises most people): the 16 KB screen is not linear by scanline. Each character row is 8 scanlines of 80 bytes, but the 8 scanlines of one row are `&800` apart:
  ```
  addr = &C000 + (y / 8) * 80 + (y % 8) * 0x800 + byte_in_line
  ```
  This comes from the CRTC: `MA` supplies the 80-byte line offset, while `RA` (raster address 0–7) selects bits 11–13 of the video address. The standard CRTC start is `MA = 0x3000` (R12/R13), which maps to `&C000`.
- **Mode 1 packing** (used by `examples/mandelbrot_cpc.c`): pixel `p` in a byte uses bit `7-p` for colour bit 0 and bit `3-p` for colour bit 1:
  ```
  byte = (colour & 1) ? (0x80 >> p) : 0
       | (colour & 2) ? (0x08 >> p) : 0
  ```
  Each byte holds four pixels; the two bytes of a CRTC character hold eight.
- **Ports** (all 16-bit port addresses; the low byte is usually ignored):
  - `&7Fxx` Gate Array: write `pen` to select a pen, `0x40|colour` to set its colour, `0x80|mode` to set mode/ROM configuration (`mode` bits 0–1, bit 2 = lower ROM disable, bit 3 = upper ROM disable).
  - `&BCxx` / `&BDxx` CRTC register select / data.
  - `&F4xx` / `&F5xx` / `&F6xx` / `&F7xx` 8255 PPI ports A/B/C/control (keyboard, tape, sound; ROM paging is via the Gate Array).
- **Palette**: 27 colours; the Gate Array takes a 5-bit hardware colour number. `20` = black, `11` = bright white, `21` = bright blue, `18` = bright green.
- **Outputs**:
  - `.dsk`: CPCEMU DSK, 40 tracks × 1 side × 9 sectors × 512 bytes, with an AMSDOS `MANDEL.BIN` binary loaded at `&4000`. On a 664 (or a 464 with DDI-1) run it from BASIC with `RUN"MANDEL`.
  - `.sna`: CPCEMU 64 KB snapshot (`"MV - SNA"`, 256-byte header + 64 KB RAM) accepted by MAME, Caprice32, WinAPE and Arnold.
- **Example**: [examples/mandelbrot_cpc.c](file:///home/lasarux/git/cfabric/examples/mandelbrot_cpc.c) (320×200 Mode 1 Mandelbrot with Q4.6 fixed point). The README screenshot is a MAME `cpc464` capture of the `.sna`, cropped to the 640×200 active display area.
