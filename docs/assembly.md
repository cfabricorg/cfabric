# Assembly

CFabric encodes assembly in-process for ARM64, x86-64, and RV64. It accepts
standalone `.s` files and a subset of C inline assembly.
Runnable samples are in [examples/asm](../examples/asm).

## Standalone files

CFabric selects the assembler for `.s` files. Use `--lang=asm` to select it
explicitly. Instructions and directives are lowercase. Separate statements with
newlines or semicolons. Use `//` for line comments on all three targets. A line
whose first nonblank character is `#` is also a comment. On x86-64 and RV64,
`#` can start a comment after an instruction.

`.text` selects the code section. Define symbols with `name:` and export them
with `.globl name` or `.global name`. Export one name per directive. An
exported symbol must be defined in the same file. The subset covers text labels
and straight-line routines. Branch and call operands, data directives, alignment
directives, macros, and preprocessed `.S` files are unsupported.

For example, save this as `answer.s` on macOS ARM64:

```asm
.text
.globl _main
_main:
    mov w0, #42
    ret
```

```sh
./cfabric --arch=arm64 --emit-only --disasm answer.s
./cfabric -c answer.s -o answer.o
./cfabric --exe answer.s -o answer
```

`--emit-only --disasm` shows encoded bytes for any supported assembly target.
The existing `-c` object modes accept assembly on ARM64 hosts (Mach-O or ELF)
and for Windows x86-64 (COFF). Objects preserve the label spelling, so use
`_main` for the Mach-O example and `main` for ELF or COFF. Hosted ARM64
executable and shared-library builds can also take `.s` files alongside C
sources and objects.

For direct execution on the matching host, name the entry point `main`.
`--link main.c helper.s` links and runs a mixed program in the native JIT.
Export the helper under the spelling used by C, such as `sum_pair`. Assembly
routines are responsible for following the target calling convention.

## Portable leaf functions

For a small arithmetic routine that should run in a browser or on RISC-V,
put `.arch armv8-a` before the first symbol. On ARM64 the assembler encodes
the instructions directly. On Wasm, RV32 and RV64 it lowers the following
subset to integer IR. Wasm also accepts this subset without the directive.

```asm
.arch armv8-a
.text
.global main
main:
    mov x0, #6
    mov x1, #7
    mul x0, x0, x1
    ret
```

Each label starts a new function with no arguments. Initialize registers
with `mov` from an unsigned 16-bit immediate, an initialized register or
`xzr`. The available register operations are `add`, `sub`, `mul`, `and`,
`orr` and `eor`. End each function with `ret` to return `x0`. These
operations use the low 32 bits on RV32. Branches, memory operands and
inline assembly are outside this subset.

## Instructions

The following instructions work both in standalone files and in inline
templates.

| Target | Instructions |
| --- | --- |
| ARM64 | `nop`, `yield`, `wfe`, `wfi`, `sev`, `sevl`, `brk #imm16`, `dmb domain`, `dsb domain`, `isb`, `isb sy` |
| x86-64 | `nop`, `pause`, `lfence`, `mfence`, `sfence`, `int3` |
| RV64 | `nop`, `fence`, `ebreak` |

ARM64 `dmb` and `dsb` accept `oshld`, `oshst`, `osh`, `nshld`, `nshst`,
`nsh`, `ishld`, `ishst`, `ish`, `ld`, `st`, and `sy`. RV64 `fence` uses the
default `iorw, iorw` encoding with no explicit operands.

ARM64 also supports `mov`, `mvn`, and `neg` with a destination and one
source, and `add`, `sub`, `mul`, `smulh`, `umulh`, `and`, `orr`, `eor`,
`lsl`, `lsr`, `asr`, `udiv`, and `sdiv` with a destination and two
sources. Standalone files use `x0` through `x30` or `xzr` for these register
forms. Standalone files also accept operandless `ret` on all three targets
and ARM64 `mov xN, #imm16` or `mov wN, #imm16` with an unsigned 16-bit
immediate.

## C inline assembly

Use `asm`, `__asm`, or `__asm__`, optionally with `volatile`. Separate
instructions inside a template with semicolons or newlines. An empty
template can serve as a compiler barrier.

ARM64 register templates take 64-bit integer inputs with `"r"` and writable
outputs with `"=r"` or `"=&r"`. Operands are numbered with outputs first.
Use references such as `%0` or `%x0` for numbered operands and `%[sum]` or
`%x[sum]` for named operands. The compiler allocates the registers.
Templates accept the `"memory"` and `"cc"` clobbers.

```c
unsigned long long add_pair(unsigned long long a, unsigned long long b) {
    unsigned long long sum;
    asm ("add %x[sum], %x1, %x2"
         : [sum] "=r"(sum) : "r"(a), "r"(b));
    return sum;
}
```
