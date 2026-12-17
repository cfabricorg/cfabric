# HolyC

CFabric uses the [aholyc lexer and parser](../src/frontend/holyc/UPSTREAM.md)
and lowers the typed syntax tree directly to CFabric IR. The Makefile builds
this experimental frontend by default. The compiler embeds its HolyC prelude,
so installed binaries can run programs without an aholyc checkout.

**Compile only trusted HolyC files and includes.** A `#exe` block runs native
code inside the compiler, including during object emission, cross-compilation
and calls to `cf_compile_holyc`. It can call native functions and modify the
compiler's token stream. There is no sandbox.

## Getting started

```sh
make
./cfabric examples/holyc/hello.HC Terry
./cfabric --lang=holyc -e '"answer %d\n", 6 * 7;'
./cfabric --exe -o /tmp/squares examples/holyc/squares.HC
/tmp/squares
```

Use `.HC`, `.hc` or `.holyc` files, or select `--lang=holyc` (alias `hc`).
Use `-I` for include directories and `-DNAME=value` for object macros. A
HolyC-only build is available with `make FRONTENDS=holyc`.

To inspect [LLVM IR](llvm-target.md) before building the executable, run
`./cfabric --arch=llvm examples/holyc/squares.HC -o squares.ll` and then
`clang -O2 squares.ll -o squares`.

## Choosing a dialect

`--lang=holyc` selects the frontend. The `-std=` option applies to the
source file, included files, `#exe` blocks and generated code.
Try the [same calculation in both dialects](../examples/holyc/README.md).

```sh
./cfabric -std=holyc examples/holyc/standard/readings.HC
./cfabric -std=holyc-lang examples/holyc/extensions/readings.HC
```

| Feature | `-std=holyc` | `-std=holyc-lang` (default) |
| --- | --- | --- |
| Startup | Top-level code, explicit calls | Also calls `Main` in a declarations-only file |
| Types | Explicit types, `F64`, `sizeof`, `offset` | Adds `F32`, `auto`, `typeof`, `alignof` |
| Control flow | Ordinary loops, `break`, `goto`, switch ranges | Adds range loops, `continue`, declarations and initializers in `if` |
| Class parameters | Pointers | Pointers or copies by value |
| Linkage | `extern`, `_extern`, `import`, `_import` | Also accepts `extern "c"` |
| Preprocessing | Object macros, `#if`, `#ifdef`, `#ifndef`, `#else`, `#exe` | Adds `#elif`, `#ifjit`, `#ifaot` |
| aholyc comment hints | Ordinary comments | Recognized, including `@align` and `@bits` |

CFabric defines `__HOLYC_LANG__` only in extended mode. Use
`#ifdef __HOLYC_LANG__` to guard an alternative implementation. In core
mode extension keywords remain available as identifiers.

## Standard HolyC subset

The core follows TempleOS-style HolyC as supported by CFabric's aholyc-based
parser. It is a portability check for this subset. Both modes use CFabric's
hosted runtime, so compiling in core mode alone cannot guarantee a program
will run in TempleOS.

Top-level statements and global initializers run in source order. A function
named `Main` is an ordinary function in core mode. Write `Main;` to call it.
Functions support implicit calls, default arguments and variadic `argc` and
`argv`. Other shared features include packed classes and unions, nested
array initializers, `$$`, postfix casts, chained comparisons and `try`/`catch`.
See [grades.HC](../examples/holyc/standard/grades.HC) for a variadic function
that throws and handles a packed character constant.

## holyc-lang extensions

The extended mode implements selected features of
[holyc-lang](https://github.com/Jamesbarford/holyc-lang). In a file containing
only declarations and definitions, CFabric runs global initializers and then
calls `Main()` or `Main(I32 argc, U8 **argv)`. This hosted entry point receives
the program name in `argv[0]` and returns an integer exit status or `U0`.
An explicit script controls its own startup, so a trailing `Main;` runs once.

`auto` infers each variable's type from its initializer. A function with an
`auto` return type uses its first return, so recursive calls need a known
return type. Write class return types explicitly. In an `if` header,
`if (auto p = Find(key); p)` keeps `p` in scope through both branches.
`typeof` returns the type name as a string and `alignof` returns its alignment
in bytes. Like `sizeof`, both accept a type or an unevaluated expression.

Range loops visit arrays or classes with an integer `size` and an array or
pointer named `entries`. Each iteration copies the element into the loop
variable. The [extension prelude](../src/frontend/holyc/extensions.hc)
provides `ReAlloc` and the `New`, `Push` and `Release` functions for
`IntVec`, `FloatVec` and `PtrVec`. See [primes.HC](../examples/holyc/extensions/primes.HC).

`#ifjit` and `#ifaot` test `__HCC_JIT__` and `__HCC_AOT__` respectively.
They select the output mode even when a `#exe` generator runs on the host.
Both modes support backslash line continuations. CFabric does not implement
holyc-lang's `#link` directive.

## CFabric and hosted behavior

In both modes, a script's top-level `argv[0]` is the first **user argument**.
A top-level `return` sets the process exit status. Exceptions propagate through
HolyC calls within the same compilation unit. Each unit has one task for
`Fs->except_ch` and `Fs->catch_except`. The compile-time API, assembler targets
and native calling conventions below are specific to the host implementation.

CFabric keeps packed class layout in both modes. In extended mode, put the
aholyc hint `/* @align */` before `class` for naturally aligned members.
Class results and by-value arguments use caller-owned copies.
Pass pointers across a C boundary. Postfix casts
between `I64` and `F64` preserve the bits of a variadic slot. Use `ToI64`
or `ToF64` for numeric conversions. `F32` values promote to `F64` in varargs.

### Compile-time code

Start `#exe` on its own line. The host JIT runs the block during preprocessing.
`StreamPrint` inserts HolyC source at that point. The preprocessor then reads
the inserted text, including any new directives.

```c
I64 Twice(I64 x) { return x * 2; }

I64 Answer()
{
    #exe { StreamPrint("return %d;", Twice(21)); }
}

"%d\n", Answer;
```

The example prints `42`. Completed definitions above the block are available
to the generator. Each block gets fresh storage and skips earlier top-level
statements, including global initializers. An unfinished enclosing function
and its locals are outside the generator's scope.

`ExeStream()` exposes the tokens after the block. `ExeStreamSet(t)` changes
where preprocessing resumes. See [the compile-time API](../src/frontend/holyc/exe.hc)
for the token layout, `Cd`, and `Now`. Each block can inject up to 1 MiB of
text, including the newlines added by `StreamPrint`. A translation unit can
execute up to 256 blocks. Use ordinary single-file compilation for generators.
The explicit `--link` pipeline does not support `#exe`.

### Assembly

[inline.HC](../examples/holyc/inline.HC) increments a variable on ARM64,
x86-64 and RV64. Separate instructions with newlines or semicolons. Use
`@@name:` for labels private to a block.

```c
I64 AddOne(I64 value)
{
    asm {
        LDR X9, [&value]
        ADD X9, X9, 1
        STR X9, [&value]
    };
    return value;
}
```

CFabric emits fixed instructions such as `NOP` and memory barriers inline.
Blocks that use registers run as private leaf routines. The compiler passes
addresses for `&name` operands in unused argument registers and preserves
live values across the call. Use caller-saved scratch registers. The memory
operations below read or write eight bytes, so use eight-byte storage.

| Target | Examples of supported instructions | Named memory operand |
| --- | --- | --- |
| ARM64 | `MOV`, `ADD`, `SUBS`, `LDR`, `STR`, `B.EQ`, `B.NE`, `SVC` | `[&value]` |
| x86-64 | `MOVQ`, `ADDQ`, `SUBQ`, `JZ`, `JNZ`, `SYSCALL` | `&value[RBP]` or `[&value]` |
| RV64 | `li`, `addi`, `ld`, `sd`, `beqz`, `bnez`, `ecall` | `0(&value)` |

For a file-scope routine, put one entry label at the start of the block,
end it with `RET`, and bind the label to a HolyC signature. The routine
uses the target calling convention. This ARM64 example returns 42.

```c
asm { _ANSWER:: MOV X0, 42; RET };
public _extern _ANSWER I64 Answer();
"%d\n", Answer;
```

The built-in assembler accepts a subset of register, immediate and memory
forms. Unsupported instructions and assembler data directives produce
diagnostics. `HAS_ASM`, `IS_ARM_64`, `IS_X86_64` and `IS_RISCV` describe the
output target. For assembly inside `#exe`, select instructions with
`IS_HOST_ARM_64`, `IS_HOST_X86_64` or `IS_HOST_RISCV` instead. Host assembly
can generate source even for a Verilog output.

## Interoperability and tests

Declare exported functions `public` when linking objects. Bodyless `extern`
functions use the C ABI, including C varargs. Extended mode also accepts the
spelling `extern "c"`. A C caller of a HolyC variadic
function passes the additional argument count and a pointer to 64-bit slots.
For embedding, use [cf_compile_holyc and cf_get_fn](../include/cfabric.h).
The library uses extended mode and leaves top-level runtime statements in
the generated `main`.

The [hosted prelude](../src/frontend/holyc/prelude.hc) provides formatting,
allocation, strings, math and bit operations. Locked bit operations require
ARM64, x86-64 or LLVM. Programs that depend on the full TempleOS runtime or
aholyc's platform libraries may need their own bindings.

```sh
make test-holyc
make test-holyc-upstream AHOLYC_ROOT=../aholyc
make test-holyc-lang HOLYC_LANG_ROOT=../holyc-lang
```

The optional second target compares selected programs from a trusted aholyc
checkout with their expected output under the JIT and as native executables.
With the C frontend enabled it also tests variadic calls in both directions.
The third target runs selected self-checking programs from a trusted
holyc-lang checkout. It checks their reported results and compares JIT and
native output. Neither checkout is needed for `make test-holyc`.
