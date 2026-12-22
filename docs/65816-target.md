# CFabric WDC 65C816 Backend & SNES Target Guide (`--arch=65816`)

Technical reference for `cfabric --arch=65816`, covering the compiler's
16-bit native-mode codegen and the **SNES** (LoROM) cartridge layout. Output
is selected from the `-o` extension: `.sfc` writes a Super Nintendo LoROM
cartridge, anything else a raw image loaded at `$8000`.

---

## Compiler Architecture (`bitstream_65816.c` & `w65816_enc.c`)

The 65816 is a 6502 superset with a variable-width register file, so the
backend keeps the 6502's **ILP16** C model (`sizeof(int) == 2`,
`sizeof(void*) == 2`, `char` 8-bit) and its zero-page pseudo-register /
software-stack design, but emits native-mode 16-bit operations.

### Register model

Emitted code runs in **native mode with 16-bit A and X/Y** (`m=0`, `x=0`) and
direct page `D=0`. Every IR value is one 16-bit word:

| Address | Symbol | Role |
| :--- | :--- | :--- |
| `$02–$03` | `ZP_ACC` | 16-bit accumulator (A) and return value |
| `$04–$05` | `ZP_OP1` | 16-bit secondary operand |
| `$06–$07` | `ZP_OP2` | multiply/divide scratch |
| `$08–$09` | `ZP_PTR` | indirect pointer for `(ZP_PTR),Y` |
| `$0A–$0B` | `ZP_SP` | 16-bit software stack pointer (grows downward) |
| `$0C–$0D` | `ZP_FP` | 16-bit software frame pointer |
| `$0E–$0F` | `ZP_TMP` | signed-compare / division temporary |

The hardware stack `S` stays in page 1 (`$01FF`), so `JSR`/`RTS` and the
software stack never share space in practice.

### Calling convention and frame layout

Same shape as the 6502 backend: the caller pushes arguments (one word each)
in reverse order, the callee pushes the previous `ZP_FP`, reserves
`frame_bytes = 2 * max_slot + local_mem_bytes`, and sets `ZP_FP = ZP_SP`.
Local / spill slot `k` lives at `(ZP_FP),Y` with `Y = 2*k`; the saved `ZP_FP`
sits at `Y = frame_bytes` and incoming argument `p` at
`frame_bytes + 2 + 2*p`.

### Code Generation Notes

- **16-bit everywhere**: adds, loads and stores are single instructions;
  `ASL/LSR/ROL/ROR` on a direct-page word shift all 16 bits.
- **Shared runtime** (`s_rt_*`, emitted before user functions):
  `mul16` (shift-add), `udiv16` (restoring division with overflow-aware
  remainder), `sdiv16` (sign handling around `udiv16`).
- **Signed comparisons** flip bit 15 of both operands before `CMP`, so the
  unsigned carry/zero flags encode the signed order (same trick as the 6502
  backend).
- **Byte stores** (`char` through a pointer) switch to 8-bit A with
  `SEP #$20` / `REP #$20` around the store.
- **`putchar`**: no console device exists on the SNES target, so it is a
  no-op; programs write the PPU directly.

---

## SNES Target Details (`bm_65816.c`)

### LoROM cartridge layout (`.sfc`)

| Region | CPU address | File offset |
| :--- | :--- | :--- |
| Program (32-byte stub at `$8000`, code at `$8020`) | `$80:8000` | `0x000000` |
| Internal header | `$80:FFC0–$80:FFDF` | `0x007FC0` |
| Vectors | `$80:FFE4–$80:FFFF` | `0x007FE4` |

The image is padded to 256 KB. LoROM maps each 32K bank `$80+n:8000-$FFFF`
to file block `n*32K`.

- **Internal header**: title `CFABRIC SNES`, map mode `$20` (LoROM),
  cartridge type `$00`, ROM size `$08` (256K), SRAM `$00`, country `$01`
  (USA/NTSC), license/version `$00`, and the checksum pair
  (`complement`, `checksum`) computed over the padded ROM with the checksum
  fields zeroed, plus `$1FE`.
- **Vectors**: `RESET` points at `$8000`; NMI, IRQ, BRK, COP and ABORT (both
  native and emulation sets) point at an `RTI` in the stub.
- **Startup stub** (32 bytes at `$8000`): `SEI`, `CLC`, `XCE` (native mode),
  `REP #$30` (16-bit A/X/Y), initialise the software stack pointer, call
  init/main, then spin. Reset already leaves `S=$01FF` and `D=$0000`.
- **Memory map used by examples**: WRAM `$0000–$1FFF` (mirrored), PPU
  `$2100–$213F`, APU `$2140–$217F`, ROM `$8000–$FFFF` in bank 0. All
  pointers are 16-bit, so a program must stay inside bank 0.

### PPU Notes for the Example

- `INIDISP` (`$2100`): `$80` forced blank while programming, `$0F` full
  brightness.
- `BGMODE` (`$2105`) `$01`: Mode 1 (BG1 4bpp). `BG1SC` (`$2107`) `$E0` puts
  the 32×32 tilemap at VRAM byte `$E000`; `BG12NBA` (`$210B`) `$00` puts BG1
  tile data at `$0000`. `TM` (`$212C`) `$01` enables BG1 on the main screen.
- `VMAIN` (`$2115`) `$80`: VRAM address increments after the high-byte
  write, so a 16-bit store to `$2118` writes one VRAM word (VMDATAL/H are
  adjacent).
- Palette: `CGADD` (`$2121`) selects the colour, then two `CGDATA` (`$2122`)
  writes per 15-bit BGR555 colour.

---

## Building, Testing & Running

```sh
# SNES 4bpp Mandelbrot (256x224, 896 unique tiles)
make snes-mandelbrot

# 65816 codegen tests on the in-tree w65816 runner
make test-65816-emu

# LoROM header/vectors/checksum + PPU image reconstruction test
make test-65816-snes

# Play it
mesen build/snes/mandel_snes.sfc    # or bsnes / snes9x
```

## Limitations

- Single bank (`B=K=0`) and 16-bit pointers: no bank-crossing data, no
  far calls to other banks.
- No floating point, no interrupts/HDMA/NMI handlers, no sprites/DMA in
  generated code - examples program the PPU directly.
- Register allocation is spill-all (like the 6502 backend): every value
  lives in a frame slot.
- `putchar` has no console to talk to on this target.
