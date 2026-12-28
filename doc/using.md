# Use cases

Four ways to use CFabric, in increasing order of embedding. The short versions
live in the [README](../README.md).

## 1. Standalone C99 JIT & native compiler

```sh
./cfabric examples/c/sudoku.c                   # compile & JIT in ~6 ms
./cfabric --stats examples/c/raytracer.c        # print IR/pass/timing stats
./cfabric -o app main.c util.c --jobs 8         # parallel native build
```

Real-world demos: **Doom** ([`doom.md`](../docs/doom.md)), **TIGR**
(`examples/c/tigr`), **1987 Juggler** (`examples/c/juggler`), and **SQLite 3.55**
(`make test-sqlite`, [`sqlite.md`](../docs/sqlite.md)).

For C programs using `<curl/curl.h>`, install the libcurl development files.
Select executable output before the source and put libraries after it. In JIT
mode, arguments after the source go to the program, so use `--pkg` before the
source to load the library.

```sh
./cfabric -o app main.c -lcurl
./cfabric --pkg libcurl main.c
```

Use `-` to read one source file from standard input. A pipe or redirected file
also works without the final `-` when no input file is named. The default
frontend is C. Select TypeScript with `--lang=ts` or `-x ts`.

```sh
printf '%s\n' 'int main(void) { return 42; }' | ./cfabric -
printf '%s\n' 'console.log("Hello World");' | ./cfabric --lang=ts -
printf '%s\n' 'console.log("Hello World");' | ./cfabric --lang=ts --target=i386-dos --stats -o hi.exe -
```

The compiler reads until EOF. To send input to a running program instead,
compile from a file or use `-e` and leave stdin for the program.

### Debugging native code

Source debugging is off by default. Put the options before the input file.

```sh
./cfabric -g -o app main.c
./cfabric --debug-file=app.debug -o app main.c
./cfabric -g -c -o fib.o examples/micro/python/fib.py
```

`-g` embeds DWARF v4 line tables and function ranges in ELF or Mach-O output.
`--debug-file=PATH` implies `-g` and puts the DWARF in a separate file.
`-g0` cancels either option. All frontends emit original source locations
(including the generated-C MicroWren and micro frontends, TypeScript, and the
direct-IR frontends). Optimization stays enabled, so a line may have multiple
addresses or no code. Local variables and types are not emitted.

- With `-c`, the separate file is a matching relocatable object with debug
  sections and relocations. Use the debug object when linking with symbols.
- Executables and shared libraries use the system linker. On ELF hosts split
  output uses `objcopy` and a GNU debug link. On macOS, `dsymutil` resolves the
  linked addresses. Separate output is a flat Mach-O dSYM that LLDB can load
  with `target symbols add app.debug`.
- Bare-metal ELF kernels support both modes. Raw ARM64 kernels require
  `--debug-file=PATH` and produce an ELF companion at the kernel load address.

JIT execution and non-native output formats (Verilog, wasm, JVM, GPU) do not
emit DWARF. Hosted `--exe` builds that use the internal in-process linker
forward the line table through the object/snapshot merge paths; the x86-64
fused Wren-native/C CORE translation-unit path does not emit DWARF.

## 2. Embeddable micro-JIT (`libcfabric`) & Meson image library

```c
#include "cfabric.h"
// Compile C99 in-process and call native function pointers with zero wrapper overhead
```

For position-independent mapped images without CLI/experimental frontends,
build with [`../meson.build`](../meson.build) (`include/cf_image.h`).

## 3. Verilator-clean FPGA HLS (`--verilog`)

```sh
./cfabric --verilog -o accel.v tests/programs/03_dsp_fusion.c
./cfabric --verilog --tb -o vga_bars.v examples/fpga/mimas_v2/vga_bars.rs
```

- Infers exact `[W-1:0]` port, register, and wire widths (`1`–`64` bits) and
  shares a multi-cycle restoring `ST_DIV` divider (`--verilog-comb-div` for
  single-cycle).
- Guards simulation `$display` calls with `` `ifndef SYNTHESIS `` and honors
  `#pragma cf hls kernel|pipeline|unroll`.
- Verified with `tests/backends/fpga/test_fpga_hls.py` (Verilator + Mimas V2 VGA
  640×480 color bars + `yosys synth_xilinx -family xc6s`) and
  `tests/backends/fpga/test_fpga_synth.py` (4/4 passing `nextpnr-ice40 --up5k`).

## 4. Bare-metal kernels (`--bare-metal`)

```sh
./cfabric --bare-metal --arch=arm64 -o cos_arm64.bin examples/c/cos_kernel_arm64.c
./cfabric --bare-metal --arch=x64   -o cos_x64.elf   examples/c/cos_kernel_x64.c
./cfabric --bare-metal --arch=rv64  -o cos_rv64.elf  examples/c/cos_kernel_riscv64.c
./cfabric --bare-metal --arch=arm32 -o cos_arm32.elf examples/c/cos_kernel_arm32.c
```

## 5. Netlist viewers

| Composition (`gb_netlist.svg`) | Wiring (`gb_netlist_graph.svg`) |
| :---: | :---: |
| ![Game Boy netlist by node kind](../docs/img/gb_netlist.svg) | ![Game Boy netlist graph](../docs/img/gb_netlist_graph.svg) |

Interactive, dependency-free netlist viewers can be generated from `--netlist`
output:

```sh
make netlist-graph && open docs/netlist/gb_netlist.html
make doom-graph DOOM_SRC=/path/to/doomgeneric && open docs/netlist/doom.html
```
