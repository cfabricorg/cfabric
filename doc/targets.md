# Targets

Every backend CFabric can emit, grouped by tier. Each row links to the full
guide for that target.

## Native & hosted

ARM64, x86-64, RV64, x86-32, wasm32, Windows x64 (`PE32+`/`COFF`).

Full C99 + `libc` FFI, in-process JIT (host ISA), `-c` objects, `--link --jobs N`,
`--parallel`.

Docs: [`architecture.md`](../docs/architecture.md), [`windows-target.md`](../docs/windows-target.md)

## BPF

`--target=bpfel-linux`, `--target=sbpf-solana` — experimental native eBPF objects
and Solana sBPF v0 programs from freestanding C.

Docs: [`bpf-target.md`](../docs/bpf-target.md)

## LLVM IR

`--arch=llvm` or `--llvm` — emit a readable `.ll` module from C or HolyC. Use
Clang to optimize and link it.

Docs: [`llvm-target.md`](../docs/llvm-target.md)

## JVM

`--jvm` → one `CFProgram.class` (classfile v52).

Scalar integer/FP C, branches, recursion, calls, typed memory, address-taken
locals, a libc shim (`printf`/`snprintf`, `malloc`, `memcpy`, strings, `strto*`,
math), function pointers, atomics, variadic definitions, computed goto, `alloca`,
`qsort`, a runtime-`printf`/`vsnprintf` formatter, `strto*` saturation and
`inf`/`nan`/hex spellings, a `malloc` free list with coalescing, per-object SROA
scoping, through a verified typed stack IR. Provably-safe globals are Java
primitive arrays; the rest uses a shadow `byte[]` heap. A verifier-derived
`StackMapTable` feeds the v52 verifier, >64 KiB methods (frames included) split
into state-passing single-entry regions of blocks, and self tail calls loop. No
native SIMD lowering (vectorised C runs as scalar). 50/50 programs in the
differential corpus match `clang -O2` byte-for-byte on stdout.

Docs: [`jvm-target.md`](../docs/jvm-target.md), [`micro-java.md`](../docs/micro-java.md), [`jcl-reuse.md`](../docs/jcl-reuse.md)

## FPGA HLS

Verilog-2001 (`--verilog`), Lattice iCE40UP5K, Spartan-6 (Mimas V2).

Exact-width `[W-1:0]` FSMD, multi-cycle `ST_DIV`, `#pragma cf hls`,
`#[hw]`/`@hw`/`@hls`.

Docs: [`fpga-hls.md`](../docs/fpga-hls.md), [`M6_FPGA_SYNTHESIS.md`](../docs/M6_FPGA_SYNTHESIS.md),
[`examples/fpga/mimas_v2`](../examples/fpga/mimas_v2/README.md)

## LoongArch

LA64 (LP64D) — experimental QEMU virt images, standalone Linux executables and
relocatable ELF64 objects.

Docs: [`loongarch64-target.md`](../docs/loongarch64-target.md)

## Enterprise

s390x (IBM z/Architecture, big-endian LP64) — experimental scalar FP and integer
atomics. Built-in big-endian ELF64 linker, static Linux syscall startup,
standalone z/OS images with IBM-1047 literals and simulated side-deck imports.
Native GOFF/XPLINK, SIMD and TLS remain unsupported.

Docs: [`s390x-target.md`](../docs/s390x-target.md)

## Embedded & retro

AVR5 (ATmega328P, Intel HEX or raw flash), ARM32 (ARMv7-A), RISC-V 32 (RV32IMAFD),
PowerPC 32 (PPC440), MIPS32 (big-endian O32), PlayStation 1 (MIPS R3000A, PS-X EXE),
Nintendo 64 (MIPS R4300i, cartridge ROM), Sega Genesis (M68000, cartridge ROM),
Sega Saturn (SH-2, CD image / boot ROM cartridge), OpenRISC 1000, Xtensa
(ESP32/S2/S3), Z80 (CP/M, ZX, MSX1, MSX2, Amstrad CPC), Game Boy SM83, 6502
(C64, Apple II/I, BBC Micro, Atari 800, NES), 65816 (SNES), 68000 (Atari ST,
Amiga), 8086 (`.COM`/`.EXE`), i386/DOS protected-mode `.EXE`, PDP-11.

Experimental integer C subsets validated against vendor assemblers
(`xtensa-esp-elf-as`, `sjasmplus`, `ca65`, `m68k-elf-as`) and emulators; the
32-bit ARM, RISC-V, PowerPC, MIPS and OpenRISC images are booted under QEMU, the
PS1 image runs in PCSX-Redux, the N64 image in ares, the Genesis image in
jgenesis and MAME, and the Saturn SH-2 code under QEMU sh4 (full Saturn BIOS
boot is experimental and not yet verified).

Docs: [`avr-target.md`](../docs/avr-target.md), [`arm32-target.md`](../docs/arm32-target.md),
[`rv32-target.md`](../docs/rv32-target.md), [`ppc32-target.md`](../docs/ppc32-target.md),
[`mips32-target.md`](../docs/mips32-target.md), [`ps1-target.md`](../docs/ps1-target.md),
[`n64-target.md`](../docs/n64-target.md), [`genesis-target.md`](../docs/genesis-target.md),
[`saturn-target.md`](../docs/saturn-target.md), [`or1k-target.md`](../docs/or1k-target.md),
[`xtensa-plan.md`](../docs/xtensa-plan.md), [`z80-8bit-graphics.md`](../docs/z80-8bit-graphics.md),
[`6502-targets.md`](../docs/6502-targets.md), [`65816-target.md`](../docs/65816-target.md),
[`68k-targets.md`](../docs/68k-targets.md), [`dos-8086-target.md`](../docs/dos-8086-target.md),
[`dos32-target.md`](../docs/dos32-target.md), [`pdp11-target.md`](../docs/pdp11-target.md)

## Inline syscalls

On Linux x86-64, AArch64, RV64 and s390x, the experimental
[`--syscalls` flag](../docs/linker.md#experimental-inline-syscalls) can make static
binaries smaller by replacing selected libc calls with inline kernel calls.
On macOS arm64 and x86-64, the same flag inlines selected BSD syscalls.
Inlined calls do not set `errno`.

## Retro Mandelbrot gallery

| Z80 (CP/M, ZX Spectrum, MSX1) | Game Boy SM83 (`gb_cli`) | 6502 (C64, Apple II, Apple I) |
| :---: | :---: | :---: |
| ![Z80 Mandelbrot](../docs/img/mandel_z80.png) | ![Game Boy Mandelbrot](../docs/img/mandel_gb.png) | ![6502 Mandelbrot](../docs/img/mandel_6502.png) |

| Motorola 68000 (Atari ST, Amiga) | Digital PDP-11 (in-tree interpreter) | Amstrad CPC 464/664 (Mode 1, `.dsk`/`.sna`) |
| :---: | :---: | :---: |
| ![68000 Mandelbrot](../docs/img/mandel_68k.png) | ![PDP-11 Mandelbrot](../docs/img/mandel_pdp11.png) | ![Amstrad CPC Mandelbrot](../docs/img/mandel_cpc.png) |

| MSX2 (V9938, SCREEN 5) | BBC Micro (Mode 5, Acorn DFS) | MS-DOS VGA (320×200×256) |
| :---: | :---: | :---: |
| ![MSX2 Mandelbrot](../docs/img/mandel_msx2.png) | ![BBC Micro Mandelbrot](../docs/img/mandel_bbc.png) | ![MS-DOS VGA Mandelbrot](../docs/img/mandel_dos32.png) |

| Atari 800 (ANTIC Mode 8) | NES (CHR-RAM, four shades) | SNES (BG1 4bpp, LoROM) |
| :---: | :---: | :---: |
| ![Atari 800 Mandelbrot](../docs/img/mandel_atari800.png) | ![NES Mandelbrot](../docs/img/mandel_nes.png) | ![SNES Mandelbrot](../docs/img/mandel_snes.png) |

| Vectrex (Motorola 6809, vector display) | PlayStation 1 (MIPS R3000A, GPU) | Nintendo 64 (MIPS R4300i, VI) | Sega Genesis (Motorola 68000, VDP) |
| :---: | :---: | :---: | :---: |
| ![Vectrex Mandelbrot](../docs/img/mandel_vectrex.png) | ![PlayStation 1 Mandelbrot](../docs/img/mandel_ps1.png) | ![Nintendo 64 Mandelbrot](../docs/img/mandel_n64.png) | ![Sega Genesis Mandelbrot](../docs/img/mandel_genesis.png) |
