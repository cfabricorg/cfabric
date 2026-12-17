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

Top-level statements run in source order. The first user argument is
`argv[0]`. A top-level `return` sets the exit status. Functions support
implicit calls, default arguments and HolyC variadics with `argc` and
`argv`. Other supported features include packed classes and unions,
`offset`, `$$`, postfix casts, chained comparisons and `try`/`catch`.
Exceptions propagate through HolyC calls within the same compilation unit.
Each unit has one task for `Fs->except_ch` and `Fs->catch_except`.

## Compile-time code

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

## Assembly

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
functions use the C ABI, including C varargs. A C caller of a HolyC variadic
function passes the additional argument count and a pointer to 64-bit slots.
For embedding, use [cf_compile_holyc and cf_get_fn](../include/cfabric.h).
Compilation leaves top-level runtime statements in the generated `main`.

The [hosted prelude](../src/frontend/holyc/prelude.hc) provides formatting,
allocation, strings, math and bit operations. Locked bit operations require
ARM64, x86-64 or LLVM. Programs that depend on the full TempleOS runtime or
aholyc's platform libraries may need their own bindings.

```sh
make test-holyc
make test-holyc-upstream AHOLYC_ROOT=../aholyc
```

The optional second target compares selected programs from a trusted aholyc
checkout with their expected output under the JIT and as native executables.
With the C frontend enabled it also tests variadic calls in both directions.
