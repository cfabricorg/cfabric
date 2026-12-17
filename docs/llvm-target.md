# Textual LLVM IR

`--arch=llvm` (shorthand `--llvm`) emits a single human-readable `.ll`
module. CFabric writes the IR directly from its netlist. Generation needs
no LLVM libraries or external compiler. Run Clang separately when you want
an executable.

```sh
make
./cfabric --arch=llvm examples/holyc/squares.HC -o squares.ll
head -40 squares.ll
clang -O2 squares.ll -o squares
./squares
```

For a small C example, omit `-o` or use `-o -` to print the module to stdout.

```sh
./cfabric --llvm -e 'int twice(int x) { return x * 2; }'
```

Pass one source file per invocation. Use Clang for object files, extra
sources and library flags such as `-lm`. CFabric emits only text in this
mode. There is no binary `.bc` output or automatic link step.

## Reading the module

Each function contains SSA values named `%v0`, `%v1` and so on. Mutable
slots use entry-block allocations named `%s0`, `%s1`, etc. Addressable locals
live in `%frame`. The IR keeps the fabric's 64-bit integer and address wires,
with conversions at memory accesses and function calls. Clang can promote
the slots to SSA registers and optimize the generated code at `-O2`.

Use a Clang version that accepts LLVM opaque pointers (`ptr`). Clang supplies
the target triple and may warn about overriding it. Use `-Wno-override-module`
to silence that warning. Compile for the same 64-bit host ABI used to generate
the module. In particular, `va_list` layouts and assembly depend on that ABI.
C functions in the module can pass and return records by value using a
private calling convention. Use pointers to records for calls across a
native C library boundary.

## HolyC

Compile only trusted [HolyC](holyc.md) files and includes. The host JIT
executes `#exe` blocks while generating IR. When the module goes to stdout,
CFabric routes generator messages to stderr.

`HAS_ASM` and the CPU macros select the host instruction set. CFabric's
assembler resolves local labels and encodes the instructions. The IR
contains inline assembly for simple instructions and module assembly for
functions and helpers that use registers. See
[`examples/holyc/inline.HC`](../examples/holyc/inline.HC).

## Verification

```sh
make test-llvm
make test-llvm-diff
make test-llvm-holyc-upstream AHOLYC_ROOT=../aholyc
```

The first target checks IR generation and runs the examples with Clang
at `-O0` and `-O2` when available. The second compares C programs compiled
through LLVM IR with Clang compiling the original sources. The third uses
a trusted aholyc checkout and includes a C helper that calls back into HolyC.
