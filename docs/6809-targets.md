# CFabric Motorola 6809 Backend & Vectrex Target Guide (`--arch=6809`)

Technical reference for `cfabric --arch=6809`, the Motorola 6809 code generator
and the Vectrex cartridge writer.

---

## Compiler architecture (`bitstream_6809.c`, `m6809_enc.c`)

The 6809 is a big-endian 8/16-bit CPU: two 8-bit accumulators `A` and `B` that
pair into the 16-bit `D` register, two index registers `X` and `Y`, a user
stack pointer `U` (usable as an index register) and the hardware stack pointer
`S`.  Unlike the PDP-11 there is no uniform general-register file, so the
backend uses a small fixed assignment and spills everything between IR nodes.

### Register assignment

| Register | Role |
| :--- | :--- |
| `D` (`A:B`) | 16-bit accumulator, expression result, return value |
| `X` | pointer / scratch, indirect call target |
| `Y` | scratch, effective-address base |
| `U` | frame pointer |
| `S` | hardware stack: arguments and return addresses |

### Stack frame (`U` is the frame pointer)

```
 0(U)              saved caller U (prologue PSHS U)
 2(U)              return address (JSR)
 4 + 2*k(U)        incoming stack argument k
 -2*(slot+1)(U)     spilled local / expression slot
 -frame_bytes(U)…  OP_STACK_ADDR local memory (arrays, structs)
```

- **Caller**: pushes arguments right-to-left with `PSHS D`, executes
  `JSR` (extended for compiled cores), then `LEAS 2*argc,S`.
- **Callee prologue**: `PSHS U` / `TFR S,U` / `LEAS -frame_bytes,S`; incoming
  parameters are copied into their spill slots with `LDD n,U` / `STD slot,U`.
- **Callee epilogue**: `TFR U,S` / `PULS U` / `RTS` leaves the return value in
  `D`.

### Operations

Every IR operation loads its operands from frame slots into `D`/`X`, computes,
and stores the result back.  The emitter covers constants, copies and
sign/zero extension, add/subtract/negate/absolute/bitwise-not/logical-not,
16x16→16 multiply (`MUL` on the four byte products), and/or/xor, immediate and
variable shifts, compares and conditional branches, `MUX`/`MUX_CMP_IMM`/
`MUX_TST1`, `STACK_ADDR`, string/global/function addresses, byte and word
memory loads/stores (`MEM_LD`/`MEM_ST`), calls (`CORE_CALL`, `CORE_TAIL`,
`CALL_IND`, `EXTERN_CALL`) and returns.  Conditional jumps use the inverted
short branch over a `LBRA`, with the 16-bit displacement patched once the core
is laid out, so branch distance is not a limit.

Division has no 6809 instruction, so two runtime helpers are emitted on demand
after the compiled cores:

- `_udivmod`: 16-step restoring division (`2,S` dividend, `4,S` divisor,
  quotient in `D`, remainder in `X`).
- `_sdivmod`: takes absolute values, calls `_udivmod`, then restores the signs
  (quotient sign `sign(a) ^ sign(b)`, remainder sign `sign(a)`).

### Built-in externs

Calls to declared-but-undefined functions become Vectrex BIOS calls when the
name matches one of the BIOS entry points, with arguments loaded into the
registers the BIOS expects (`A` = first argument, `B` = second, `X` = third,
`Y` = fourth) and the direct page set to `$D0` first:

| Name | Address |
| :--- | :--- |
| `Wait_Recal` | `$F192` |
| `DP_to_D0` / `DP_to_C8` | `$F1AA` / `$F1AF` |
| `Read_Btns` | `$F1BA` |
| `Intensity_a` | `$F2AB` |
| `Dot_List` | `$F2D5` |
| `Moveto_d` | `$F312` |
| `Reset0Ref` / `Reset0Int` | `$F354` / `$F36B` |
| `Draw_Line_d` | `$F3DF` |
| `Cold_Start` | `$F000` |

`exit`/`_exit`/`_Exit`/`abort` compile to `SWI` (the test runner treats `B` as
the exit status).  Any other external name compiles to a call that returns 0.

---

## Vectrex hardware

| Region | Address | Notes |
| :--- | :--- | :--- |
| Cartridge ROM | `$0000–$7FFF` | 32 KiB max |
| User RAM | `$C800–$CBFF` | 1 KiB; direct page is `$C8` |
| VIA | `$D000–$D00F` | direct page `$D0` |
| BIOS ROM | `$F000–$FFFF` | vector routines, `Wait_Recal` etc. |

The display is a vector CRT: there is no framebuffer.  `Moveto_d(y, x)` moves
the beam by `(A, B)`, `Draw_Line_d(y, x)` draws a vector by `(A, B)`, and
`Wait_Recal()` starts a frame and recenters the beam.  Coordinates are signed
8-bit deltas, roughly `-128..127` across the screen.

### Cartridge layout (`bm_6809.c`)

```
$0000  "g GCE 1982" $80          GCE copyright line
       music pointer (word)
       height width y x         title line geometry
       "M" $80                  title text
       $00                      end of title
$0014  startup stub              entry point the BIOS jumps to
$0030  compiled code             M6809_CODE_ORG
       string pool
```

The startup stub loads `S` with the top of Vectrex RAM, sets `DP = $D0`,
zeroes the writable global arena at `$C800`, clears `Vec_Misc_Count`
(`$C823`, which must be 0 for single-vector BIOS calls), then calls the
initializer (if any) and `main`, ending in `SWI`.

Writable globals live in RAM at `$C880` (above the BIOS's own variables, which
run to about `$C87D`); the cartridge image only carries code and strings.  The
stack starts at the BIOS default `$CBEA` and grows down, and the writer reserves
`$100` bytes for it and refuses an image that would not fit below `$8000`.

---

## Build and run

```sh
make                     # builds ./cfabric
./cfabric --arch=6809 -o mandel.vec examples/mandelbrot_6809_vectrex.c
make 6809-mandelbrot     # same, into build/6809/
```

`--arch=vectrex` and `--target=vectrex` are accepted aliases.  The output is a
raw GCE cartridge; load it in a Vectrex emulator such as MAME
(`mame vectrex -cart mandel.vec`) or on hardware through a flash cart.

### In-tree tests

`tests/backends/6809/m6809_run.c` is a small 6809 interpreter with the Vectrex
memory map and host stubs for the BIOS vector routines.  It records every
vector segment, so headless programs can be checked by exit status and the
Mandelbrot demo by the vectors it draws.

```sh
make test-6809-enc      # encoder golden vectors (no assembler needed)
make test-6809-emu      # 33 C programs at -O2 and -O0, plus the Mandelbrot demo
make test-6809
```

The Mandelbrot demo never exits, so the runner is stopped after two frames:

```sh
./cfabric --arch=6809 -o /tmp/mandel.vec examples/mandelbrot_6809_vectrex.c
cc -O2 -std=c99 tests/backends/6809/m6809_run.c -o /tmp/m6809_run
/tmp/m6809_run --frames 2 /tmp/mandel.vec
# frames 3 segments 258 bbox (-104,-64)-(32,64) max_frame_segs 129 ...
```

---

## Example: Mandelbrot (`examples/mandelbrot_6809_vectrex.c`)

![Mandelbrot outline on the Vectrex](img/mandel_vectrex.png)

The demo computes the set once, keeps each row's left/right envelope, records
the two contours as a compact vector command list (recenter / move / draw) and
then replays it every refresh, so no Mandelbrot arithmetic happens per frame.
Only the outer points are joined, which keeps the beam path short.  Because a
vector CRT can only sweep a bounded beam path per refresh, a full 27x27 frame
does not fit in one 50 Hz field: the picture is drawn progressively and
flickers, which is inherent to rendering a Mandelbrot on a vector display.  It uses Q10.6 fixed point (`64 == 1.0`):
the complex window is about `-1.6..1.6` on both axes, `|z|^2` is compared
against `4.0`, and multiplies are guarded so 16-bit products cannot wrap.  The
grid is `27 x 27` over `-104..104` in steps of 8, 14 iterations per point, and
the whole image is redrawn every frame.
