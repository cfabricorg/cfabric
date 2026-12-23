# CFabric Motorola 68000 (`--arch=68000` / `--arch=m68k`) Targets

CFabric includes an experimental **Motorola 68000 (`MC68000`)** bare-metal backend (`--arch=68000` or `--arch=m68k`) targeting **Atari ST** (`.prg` / `.tos`), **Commodore Amiga** (`.adf`), **Sega Genesis / Mega Drive** (`.md` / `.gen`, see [`genesis-target.md`](genesis-target.md)), and raw 68000 binaries (`.bin`).

---

## 1. Compiler Architecture & Code Generation (`ARCH_M68K`)

### Data Model & Endianness
- **ILP32**: `ARCH_M68K` is registered in `cf_target_ilp32()` (`int`, `long`, and pointers are 32-bit / 4 bytes).
- **Big-Endian**: All instruction words, displacements, immediate operands, and GEMDOS/Amiga disk headers are emitted MSB-first. Because `cfabric` lowers global initializers into a runtime `init_core` function (`OP_MEM_ST`) executed before `main()`, global arrays and structs are initialized natively in big-endian byte order at startup.
- **Alignment**: Every instruction, stack push, `LINK` frame, string pool, and BSS segment is kept at least 2-byte aligned (4-byte aligned for frames and BSS) to satisfy MC68000 alignment requirements.

### Register Model & Stack Frame (`LINK A6` / `UNLK A6`)
`src/ir/pnr.c` spills all locals and expression temporaries to 32-bit `A6`-relative frame slots (`-4*(slot+1)(A6)`), avoiding callee-save register pressure across calls and loops:

| Register | Role |
|---|---|
| `D0` | Return value, primary accumulator, first operand |
| `D1` | Second operand / shift count / remainder from division |
| `D2–D6` | Saved/restored inside 32-bit math runtime helpers |
| `A0` | Address scratch (`OP_MEM_LD` / `OP_MEM_ST`, `OP_CALL_IND`, `LEA(PC)`) |
| `A6 (FP)` | Frame pointer (`LINK A6, #-frame_bytes` / `UNLK A6`) |
| `A7 (SP)` | Hardware stack pointer |

Incoming arguments (`OP_PARAM`) are read from `+8 + 4*p(A6)` in the prologue; caller `OP_ARG` pushes arguments right-to-left onto `-(SP)` and pops `4 * argc` bytes after `BSR.W` / `JSR (A0)`.

### Position-Independent Addressing & Base 68000 Helpers
- **PC-relative globals, strings & function pointers**: `OP_GLOB_ADDR`, `OP_STR_ADDR`, and `OP_CORE_ADDR` emit `LEA 0(PC), A0` followed by `ADDA.L #delta, A0` patched with the exact signed 32-bit distance from the `LEA` extension word (`off + 2`) to the target inside `[code | str_pool | bss]`. Because both the instruction and target live inside the same contiguous image, their difference is invariant to load address, making Atari ST `.prg`/`.tos` and Amiga `.adf` binaries completely position-independent with zero GEMDOS relocation entries.
- **Comparisons & boolean materialization**: `OP_CMP` / `OP_CMP_IMM` emit `CMP.L D1, D0` / `CMPI.L #imm, D0` followed by `Scc D0` (`0x50C0 | (cc << 8)`) and `ANDI.L #1, D0` (since `Scc` writes `0xFF` or `0x00` to the low byte while leaving bits `8..31` untouched). `OP_MUX`, `OP_MUX_CMP_IMM`, and `OP_MUX_TST1` lower to `TST.L`/`CMPI.L`/`ANDI.L #1` + `Bcc.W` / `BRA.W` with 16-bit PC-relative displacements.
- **Indexed memory (`OP_MEM_LD` / `OP_MEM_ST`)**: Computes `A0 = base + (index << scale) + imm` (`scale = (aux >> 4) & 3`), then loads/stores `.B`/`.W`/`.L` according to `aux & 0x0F`, sign-extending `MEM_I8` (`EXT.W` + `EXT.L`) and `MEM_I16` (`EXT.L`) or zero-masking `MEM_U8` (`ANDI.L #0xFF`) and `MEM_U16` (`ANDI.L #0xFFFF`).
- **32-bit math runtime helpers**: Base MC68000 lacks 32×32→32 multiply (`MULS.L`) and 32/32 divide (`DIVS.L`). `bitstream_68k.c` emits shared helpers at the end of the code buffer on demand:
  - `rt_mul32`: 32×32→32 multiply via three `MULU.W` partial products (`(a_lo*b_lo) + ((a_hi*b_lo + a_lo*b_hi) << 16)`), preserving `D2–D3`.
  - `rt_smulh`: signed 32×32→high-32 multiply (`((int64_t)a * b) >> 32`) via four `MULU.W` partial products and carry-propagated sign adjustment (used by `OP_SMULH` when `opt.c` strength-reduces constant division/modulo), preserving `D2–D6`.
  - `rt_udiv32` / `rt_sdiv32`: 32-bit restoring shift-subtract division (`ADD.L D0, D0` + `ROXL.L #1, D2` over 32 iterations) returning quotient in `D0` and remainder in `D1`.
- **Shift immediates > 8**: MC68000 immediate shifts only encode counts `1..8`; larger constant shifts load the count into `D1` (`MOVEQ`) and use `LSL.L D1, D0` / `LSR.L D1, D0` / `ASR.L D1, D0`.
- **Per-core label resolution**: `cfabric` allocates label IDs per `IPCore`, so `MFIX_BR16` branch fixups are resolved at the end of each `emit_core()` call while `s_lbl[]` holds that core's labels, whereas `MFIX_CORE_CALL`, `MFIX_RT_*`, `MFIX_STR`, `MFIX_GLOB`, and `MFIX_CORE_ADDR` are resolved at the end of `cf_bitstream_emit_68k()`.

---

## 2. Target Platforms

Output format is selected automatically from the `-o` extension:

| Extension | Target | Format & Startup | `putchar` / Graphics |
|---|---|---|---|
| `.prg`, `.tos` | **Atari ST** | 28-byte GEMDOS header (`0x601A`), `PC`-relative `TEXT`, `BSS`, `Pterm(D0)` via `TRAP #1` | GEMDOS `Cconout` (`TRAP #1 #2`), XBIOS `Setscreen` / `Setpalette` / `Physbase` (`TRAP #14`) |
| `.adf` | **Commodore Amiga** | 880 KB floppy with `"DOS\0"` checksummed bootblock loading payload to `$00020000` via `trackdisk.device` `DoIO` | Direct `$DFF000` OCS/ECS Copper + 5-bitplane DMA (`320×200`, 32 colors) |
| `.bin` / other | **Raw 68000** | Loaded at `0x00001000`, `SP = 0x000F0000`, halts with `STOP #$2700` | Byte write to `0x00FF0000` (`tests/backends/68k/m68k_run.c`) |

### Video Memory Layouts (Mandelbrot Examples)
- **Atari ST (`examples/mandelbrot_68k_atari.c`)**: XBIOS `Setscreen(-1, -1, 0)` selects 320×200 16-color Low-Res, `Setpalette` installs a 16-entry RGB333 (`0x0RGB`) palette, and `Physbase()` returns the 32,000-byte framebuffer organized as **4 interleaved 16-bit bitplane words** per 16 horizontal pixels (`word[0..3]` = planes 0..3, MSB = leftmost pixel).
- **Commodore Amiga (`examples/mandelbrot_68k_amiga.c`)**: The `"DOS\0"` bootblock writes `IOStdReq` (`io_Command = 2`, `io_Length`, `io_Data = $00020000`, `io_Offset = 1024`), calls `Exec` `DoIO` (`JSR -456(A6)`), and jumps to `$00020000` in Supervisor mode. The program disables interrupts (`INTENA = $7FFF`), builds a Copper list at `$0003F000` to reload `BPL1PT..BPL5PT` every frame, sets `BPLCON0 = $5200` (320×200, 32 colors across 5 contiguous 8,000-byte planar bitplanes at `$00040000`), loads `COLOR00..COLOR31` (`$DFF180..$DFF1BE`, 12-bit RGB444), and enables Bitplane + Copper DMA (`DMACON = $8380`).

---

## 3. Building, Testing & Running in Emulators

```bash
# Encoder verification against GNU m68k-elf-as
make test-68k-enc

# 68000 CPU test suite (arith, 32-bit mul/div, shifts, loops, recursion, globals, putchar)
make test-68k-emu

# Full-color Mandelbrot demos (Atari ST 320x200 16-color + Amiga 320x200 32-color)
make 68k-mandelbrot
```

### Running in Hatari (Atari ST) & FS-UAE (Commodore Amiga)
```bash
# Atari ST (built-in EmuTOS)
hatari --fast-forward on --harddrive build/68k --auto 'C:\mandel_atari.tos'

# Commodore Amiga (built-in AROS Kickstart)
fs-uae --floppy_drive_0=build/68k/mandel_amiga.adf --amiga_model=A500 --warp_mode=1
```
