# CFabric MOS 6502 Backend & 8-Bit Target Guide (`--arch=6502`)

Technical reference for `cfabric --arch=6502`, covering the compiler's 16-bit Zero Page + software stack codegen architecture and the hardware memory maps for **Commodore 64**, **Apple II**, **Apple I**, and the **BBC Micro**.

---

## Compiler Architecture (`bitstream_6502.c` & `m6502_enc.c`)

Unlike the Z80 (which provides 16-bit register pairs `HL`/`DE`/`BC`/`IX` and a 16-bit hardware `SP`), the MOS 6502 has only 8-bit `A`, `X`, `Y` registers and a fixed 256-byte hardware stack (`$0100–$01FF`) with no `SP`-relative addressing. `cfabric` therefore compiles the **ILP16** C subset (`sizeof(int) == 2`, `sizeof(void*) == 2`, `char` is 8-bit) using a **Zero Page pseudo-register file** paired with a **downward-growing software frame/data stack**.

### Zero Page ABI (`$02–$0F`)

The `$02–$0F` range is untouched by C64 KERNAL `CHROUT` (`$FFD2`), Apple II Monitor `COUT` (`$FDED`), and Apple I Wozmon `ECHO` (`$FFEF`), allowing one unified register layout across all targets:

| Address | Symbol | Role |
| :--- | :--- | :--- |
| `$02–$03` | `ZP_ACC` | 16-bit primary accumulator and function return value (little-endian: lo, hi) |
| `$04–$05` | `ZP_OP1` | 16-bit secondary operand |
| `$06–$07` | `ZP_OP2` | 16-bit scratch / multiply accumulator / divide remainder |
| `$08–$09` | `ZP_PTR` | 16-bit indirect pointer for `(ZP_PTR),Y` memory loads/stores |
| `$0A–$0B` | `ZP_SP` | 16-bit software stack pointer (grows downward from `m6502_stack_top`) |
| `$0C–$0D` | `ZP_FP` | 16-bit software frame pointer (locals & arguments accessed via `(ZP_FP),Y`) |
| `$0E–$0F` | `ZP_TMP` | 16-bit scratch for signed comparison (`EOR #$80`) and division signs |

### Calling Convention & Stack Frame Layout

1. **Caller** pushes arguments onto the software stack in reverse order (`argc - 1` down to `0`, `ZP_SP -= 2` per 16-bit arg), executes `JSR callee`, and cleans up `ZP_SP += 2 * argc` after return.
2. **Callee prologue** pushes the caller's `ZP_FP` onto the software stack (`ZP_SP -= 2`), reserves `frame_bytes = 2 * max_slot` bytes (`ZP_SP -= frame_bytes`), and sets `ZP_FP = ZP_SP`.
3. **Frame offsets** (all unsigned `Y` in `0..254`, so `(ZP_FP),Y` works without negative offsets):
   - Local / spill slot `k`: `(ZP_FP),Y` at `Y = 2*k` (lo) and `2*k + 1` (hi)
   - Saved caller `ZP_FP`: `(ZP_FP),Y` at `Y = frame_bytes`
   - Incoming argument `p`: `(ZP_FP),Y` at `Y = frame_bytes + 2 + 2*p` (copied into `core->slots[p].spill_idx` on entry)
4. **Callee epilogue** restores `ZP_SP = ZP_FP + frame_bytes`, pops `ZP_FP`, increments `ZP_SP += 2`, and executes `RTS` with the return value in `ZP_ACC`.

### Code Generation & Runtime Helpers

- **Shared Runtime (`s_rt_*`)**: Emitted once at `code_base` before user functions (`core->jit_offset`) and called via `JSR` to keep binaries compact (~4–5 KB):
  - `s_rt_mul16`: 16-bit shift-and-add multiply (`ZP_ACC = ZP_ACC * ZP_OP1`)
  - `s_rt_udiv16`: 16-bit restoring unsigned division (`ZP_ACC = quotient`, `ZP_OP2 = remainder`)
  - `s_rt_sdiv16`: Signed 16-bit division/modulo wrapping `s_rt_udiv16`
- **16-bit Signed Comparisons**: Flip bit 15 (`EOR #$80`) on the high bytes of `ZP_ACC` and `ZP_OP1` before `SEC; SBC`, then combine low/high differences (`ORA ZP_OP2`) so `Carry` (`ACC >= OP1`) and `Z` (`ACC == OP1`) handle all signed/unsigned conditions (`CC_EQ`, `CC_NE`, `CC_LT`, `CC_LE`, `CC_GT`, `CC_GE`, `CC_LO`, `CC_LS`, `CC_HI`, `CC_HS`) uniformly.
- **Startup Stub (16 bytes)**: `CLD` (clear decimal mode) + initialize `ZP_SP = stack_top` + optional `JSR init` + `JSR main` + `RTS` (`.prg`/`.a2`/`.a1`) or `BRK` (`.bin`).
- **Built-in Intrinsic**: `int putchar(int c);` dispatches directly to the target's ROM character output routine.

---

## 6502 Target Details for CFabric

Output format, memory map, and `putchar(c)` vector are selected automatically from the `-o` extension:

| Target | Extension | Load Addr | Stub / Code Base | Software Stack | `putchar(c)` Vector |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Commodore 64** | `.prg` | `$0801` (BASIC `10 SYS 2061`) | `$080D` / `$081D` | `$9FFF` | `JSR $FFD2` (KERNAL `CHROUT`) |
| **Apple II** | `.a2` | `$0800` | `$0800` / `$0810` | `$95FF` | `ORA #$80; JSR $FDED` (Monitor `COUT`) |
| **Apple I** | `.a1` / `.mon` | `$0300` | `$0300` / `$0310` | `$7FFF` | `ORA #$80; JSR $FFEF` (Wozmon `ECHO`) |
| **BBC Micro** | `.ssd` | `$1900` (Acorn DFS) | `$1900` / `$19A0` | `$57FF` | `JSR $FFEE` (MOS `OSWRCH`) |
| **Raw Test Binary** | `.bin` | `$0800` | `$0800` / `$0810` | `$9FFF` | `JSR $FFD2` (`tests/backends/6502/m6502_run.c`) |

### 1. Commodore 64 / MOS VIC-II (`.prg` via `cfabric --arch=6502 -o out.prg`)
- **Auto-boot `.prg` header**: 2-byte little-endian load address (`$0801`) followed by a 12-byte tokenized BASIC line `10 SYS 2061` (`$080D`), jumping directly into the 16-byte startup stub and `main()`.
- **VIC-II 320×200 Hi-Res Bitmap Mode**:
  - `$D020 = 0x00`, `$D021 = 0x00` (border & background black)
  - `$D011 = 0x3B` (`BMM=1`, `DEN=1`, 25 rows)
  - `$D018 = 0x18` (Screen RAM at `$0400`, Bitmap RAM at `$2000` in VIC bank 0)
  - **Screen RAM (`$0400–$07E7`, 1,000 bytes)**: 40×25 attribute cells; upper nibble = foreground color, lower nibble = background color (`0x10` = white on black).
  - **Bitmap RAM (`$2000–$3FFF`, 8,000 bytes)**: 40×25 character cells × 8 scanlines; MSB (`0x80`) is the leftmost pixel. For cell `(cx, cy)` and scanline `line` (`0..7`):
    - `addr = 0x2000 + cy * 320 + cx * 8 + line`
- **Code & Stack**: Code sits at `$081D–$1FFF` (below bitmap RAM); `ZP_SP` starts at `$9FFF` (below BASIC ROM `$A000`).
- **Example**: [examples/mandelbrot_6502_c64.c](file:///Users/lasarux/ai/projects/compilers/cfabric/examples/mandelbrot_6502_c64.c)

### 2. Apple II / HIRES Page 1 (`.a2` via `cfabric --arch=6502 -o out.a2`)
- **Soft Switches** (write/read `0` to configure full-screen Hi-Res Page 1):
  - `$C050` (`TXTCLR`): graphics mode
  - `$C052` (`MIXCLR`): full-screen graphics (no 4-line text window)
  - `$C054` (`TXTPAGE1`): select Page 1
  - `$C057` (`HIRES`): enable 280×192 Hi-Res mode
- **HIRES1 VRAM (`$2000–$3FFF`, 8,192 bytes)**: 280×192 1-bit pixels across 40 bytes/row (7 pixels/byte; **LSB `0x01` is the leftmost pixel**, bit `7` selects NTSC artifact palette). Screen rows are interleaved across three 64-line thirds (`y = third * 64 + yc * 8 + yl`):
  - `addr = 0x2000 + (yl << 10) + (yc << 7) + third * 40 + bx`
- **Code & Stack**: Code sits at `$0810–$1FFF` (below HIRES1); `ZP_SP` starts at `$95FF` (above HIRES1, below DOS/ProDOS).
- **Example**: [examples/mandelbrot_6502_apple2.c](file:///Users/lasarux/ai/projects/compilers/cfabric/examples/mandelbrot_6502_apple2.c)

### 3. Apple I / Wozmon ASCII (`.a1` / `.mon` via `cfabric --arch=6502 -o out.mon`)
- **Display**: 40×24 uppercase ASCII terminal driven via Wozmon `ECHO` (`$FFEF`, bit 7 set, `0x0D` CR newline).
- **Formats**: `.a1` emits a flat binary at `$0300`; `.mon` emits Wozmon hex-dump lines (`0300: ...` + `0300R`) ready to paste into an Apple I monitor.
- **Example**: [examples/mandelbrot_6502_apple1.c](file:///Users/lasarux/ai/projects/compilers/cfabric/examples/mandelbrot_6502_apple1.c)

### 4. BBC Micro Model B / Acorn DFS (`.ssd` via `cfabric --arch=6502 -o out.ssd`)
- **Startup**: the 160-byte stub at `$1900` selects Mode 5 through the MOS (`VDU 22,5`), sets the four logical colours, executes `SEI`, initializes the software stack pointer, calls `main`, and ends in a `JMP` to itself. Code follows at `$19A0`.
- **Memory map**: MOS workspace `$0000-$08FF`, user RAM above that, Mode 5 screen `$5800-$7FFF` (10 KB), paged ROMs `$8000-$BFFF`, MOS `$C000-$FFFF`. The software stack starts at `$57FF`, just below the screen.
- **Mode 5 display**: 160×256, 4 colours, 2 bits/pixel. The 6845/Video ULA address mapping is character-cell based:
  ```
  addr = $5800 + (y / 8) * 320 + bx * 8 + (y % 8)
  ```
  where `bx = x / 4` is the byte column. Each byte holds four pixels:
  ```
  pixel 0 = (b7 << 1) | b3    pixel 1 = (b6 << 1) | b2
  pixel 2 = (b5 << 1) | b1    pixel 3 = (b4 << 1) | b0
  ```
- **Disk image**: 80 tracks × 10 sectors × 256 bytes (200 KB) Acorn DFS. The catalog is in sectors 0–1: 12-byte title, per-file 8-byte name/directory entries in the first sector and load/exec/length/start-sector metadata in the second, followed by the boot option and sector count. The image contains `!BOOT` and `MANDEL`, both binaries loaded and executed at `$1900`; the boot option is `RUN`, so Shift-Break starts it.
- **Example**: [examples/mandelbrot_6502_bbc.c](file:///home/lasarux/git/cfabric/examples/mandelbrot_6502_bbc.c) (Mode 5, 160×256, 4 colours, vertical symmetry).

---

## Building, Testing & Running

```sh
# Build all three 6502 Mandelbrot binaries into build/6502/
make 6502-mandelbrot

# Verify encoder byte-for-byte against ca65 (cc65)
python3 tests/backends/6502/test_6502_enc.py

# Run 6502 CPU execution tests (arithmetic, loops, recursion, pointers, putchar)
python3 tests/backends/6502/test_6502_emu.py

# 1. Commodore 64 in VICE (320x200 VIC-II bitmap)
XDG_DATA_DIRS=/opt/homebrew/share x64sc -warp -autostartprgmode 1 -autostart build/6502/mandel_c64.prg

# 2. Apple II HIRES1 (via built-in 6502 runner + VRAM dump)
cc -O2 tests/backends/6502/m6502_run.c -o build/6502/m6502_run
./build/6502/m6502_run build/6502/mandel_apple2.a2 --max-steps 800000000 --dump-vram /tmp/a2_hires.bin

# 3. Apple I ASCII
./build/6502/m6502_run build/6502/mandel_apple1.a1

# 4. BBC Micro Mode 5 (Acorn DFS disk)
make bbc-mandelbrot
python3 tests/backends/6502/test_6502_bbc.py
mame bbcb -flop1 build/bbc/mandel_bbc.ssd
# at the BASIC prompt: *RUN !BOOT   (or Shift-Break)
```
