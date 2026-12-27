# s390x target (IBM z/Architecture)

CFabric emits big-endian LP64 s390x objects and executable images. The
backend and the z/OS calling convention are experimental.

| Target | Object output | Linked image |
| :--- | :--- | :--- |
| `--arch=s390x` or `--target=s390x-linux` | ELF64 `ET_REL` for Linux | Static ELF64 with a syscall `_start` |
| `--zos` or `--target=s390x-zos` | CFabric standalone ELF64 `ET_REL` | CFabric standalone ELF64 with a `main` wrapper |

`--arch=s390`, `--arch=systemz`, `--arch=zarch` and `--target=s390x-ibm-zos`
are also accepted.

**Native z/OS compatibility.** IBM's [LP64 compiler
requirements](https://www.ibm.com/docs/en/zos/3.2.0?topic=options-lp64-ilp32)
include GOFF and XPLINK. CFabric models a parameter-list entry point in ELF
for development and simulation. The IBM binder cannot consume these objects
as native GOFF input. A native z/OS program object and Language Environment
startup remain future work.

## Compile, link and run

These examples use self-contained C files with a definition of `main` in
`main.c`. The z/OS example requires implementations of all external calls.

```sh
cfabric --arch=s390x -c main.c -o main.o
cfabric --arch=s390x -c helper.c -o helper.o
cfabric --arch=s390x --link main.o helper.o -o linux.elf
python3 tests/s390x_sim.py linux.elf arg

cfabric --zos --link main.c helper.c -o zos.elf
llvm-readelf -h -l -s zos.elf
python3 tests/s390x_sim.py zos.elf arg
```

`--link` accepts C sources, objects and `ar` archives in either mode.
`--linker=cfabric` also selects the in-tree linker. It places text at
`0x01000000`, resolves symbols, applies big-endian relocations and writes
an `ET_EXEC` image. Use `--entry=NAME` to choose another entry point.
`--gc-sections` follows relocations from that symbol. Mixing Linux and
standalone z/OS objects is an error.

## Backend shape

The spill-all emitter (`src/arch/bitstream_s390x.c`) gives every wire an
8-byte frame slot off `%r11`. It uses `%r0`-`%r5` as scratch registers and
preserves `%r6` across calls.

* `%r15` stack pointer, `%r11` frame pointer, `%r14` return address.
* The first five integer arguments use `%r2`-`%r6`. Further arguments start at
  `160(%r15)`, after the caller-provided save area. A dynamic allocation
  (`__builtin_alloca`) leaves space below it for both the save area and
  outgoing arguments.
* Integer results use `%r2`. Scalar floating-point arguments use `%f0`,
  `%f2`, `%f4` and `%f6`. The return register is `%f0`.
* Linux variadic calls use separate integer and floating-point counters.
  Register homes begin at offsets 16 and 128 in the caller's save area.
  Both classes share the stack overflow cursor.

The backend emits binary floating-point instructions for scalar arithmetic,
comparisons and conversions. Atomic read-modify-write operations use
`CSY` or `CSG`. Byte and halfword updates preserve the surrounding bytes of
the aligned word. The simulator covers register transfers and single-threaded
atomic operations. It does not model general floating-point arithmetic or
contention between processors.

Every address is materialised through an 8-byte literal pool appended to the
text using `LARL` and `LG`. `LARL` is resolved by the emitter once the pool position
is known, and each pool slot carries exactly one `R_390_64` relocation in
object mode. Calls are `BRASL` and become `R_390_PLT32DBL` relocations.

The instruction encoders live in `src/arch/s390x_enc.c`.
`tests/test_s390x_enc.py` diffs them byte-for-byte against `llvm-mc` for
`s390x-linux-gnu` (51 encodings).

## Linux images

`cfabric --arch=s390x -o prog prog.c` writes a static ELF64 `ET_EXEC`.

* The RX segment holds a 256-byte entry slot, code and string pool.
  The RW segment holds the global data.
* The `_start` stub reads `argc`/`argv`/`envp` from the initial stack, runs the
  initializer core when one exists, calls `main`, then issues
  `exit_group(248)`.
* There is no interpreter and no libc. `putchar`, `getchar`, `write`, `read`,
  `exit`, `_exit` and `abort` are lowered to Linux s390x syscalls. The
  experimental [`--syscalls` flag](linker.md#experimental-inline-syscalls)
  also inlines selected Linux calls in images, objects and source links.
  Other external calls need a definition at link time.

For a multi-file Linux link, the linker supplies `_start` if the inputs
do not define it. It adds syscall helpers only for unresolved references.
`-nostdlib` disables both facilities, so the inputs must supply the entry
point. A custom `--entry` also bypasses the generated startup code.

`-c` writes an `ET_REL` object with `.text`, `.rodata`, `.data`,
`.rela.text`, `.rela.data`, `.symtab`, `.strtab` and `.shstrtab` for a real
s390x toolchain. Global initializers are applied to `.data` (byte-swapped) or
emitted as `R_390_64` relocations when they name a string, object, function or
label.

## Experimental z/OS images

`--zos -c` marks standalone objects with `EI_OSABI = 255`. The linker
preserves this marker, selects the exported `main` wrapper by default and
keeps the wrapper's stack in zero-filled `.bss`. There is no Linux startup
or syscall code. A custom entry must handle its own initial register state.

* Calls between CFabric functions use the same integer argument registers and
  stack slots across translation units. Functions return the result in both
  `%r2` and `%r15`. Each caller saves its stack pointer before a call and
  restores it after reading the result.
* Direct external calls also build a parameter list at `%r1` containing 8-byte
  argument addresses with the high bit set on the final entry. A 72-byte
  save area at `%r13` sits inside the frame. Indirect calls expect CFabric
  functions.
* `-c` exports `main` through a small OS-linkage wrapper (parameter list in
  `%r1`, `argc`/`argv`/`envp` extracted from it, result in `%r15`).
  The wrapper establishes `%r15` from a 1 MiB static stack, preserves
  `%r2`-`%r14` and returns through `%r14`. This entry is non-reentrant.
  Other exported functions use the internal `%r2`-`%r6` convention.
* Narrow character and string literals are translated at lex time to
  IBM-1047 EBCDIC. `'A'` becomes
  0xC1, `'\n'` becomes 0x15, and `"Hello, world!"` lands in `.rodata` as
  `C8 85 93 93 96 6B 40 A6 96 99 93 84 5A`. Character arrays and scalar
  `char` initializers in `.data` therefore get EBCDIC bytes too.
* Numeric escapes specify raw bytes. UTF literals keep their encoding,
  and compiler metadata such as assembler names and visibility attributes
  stays ASCII.
* Non-XPLINK OS linkage passes a fullword `int` as the address of a 4-byte
  word. CFabric points narrow scalar parameters at the low half of their
  big-endian 8-byte staging slot, while pointers and 64-bit values use the
  whole slot.

### DLL side decks

Generate a text side deck from the visible global function and data
definitions in provider objects or archives. Pass the resulting `.x` or `.b`
file to a consumer link.

```sh
cfabric --zos -c helper.c -o helper-zos.o
cfabric --zos --link --side-deck=MATH helper-zos.o -o math.x
cfabric --zos --link main.c math.x -o consumer.elf
llvm-readelf -d --dyn-syms -r consumer.elf
```

The reader accepts a subset of IBM's [IMPORT
statement](https://www.ibm.com/docs/en/zos/3.2.0?topic=reference-import-statement).
Use one `IMPORT CODE64,'MATH','sum'` or `IMPORT DATA64,'MATH','total'`
per line, in ASCII or the IBM-1047 encoding of ASCII characters. Fixed
80-byte records are supported. Offsets and continuation records are
unsupported. The generator writes ASCII and skips local, internal and hidden
symbols. Generating a deck describes the provider's interface. It produces
no DLL code.

A static definition takes precedence. Live imports produce `DT_NEEDED`,
`.dynsym` and `.rela.dyn` entries. A loader must bind them **before entry**
using `R_390_64` for addresses and `R_390_PC32DBL` for direct calls. Direct
targets must be halfword-aligned and within the signed 32-bit halfword
range. Patching the literal pool or calls requires text relocations. There
is no system interpreter, lazy binding or native z/OS DLL loader. The
simulator's `CPU.bind_imports({DLL: {symbol: guest_address}})` models eager
binding for tests. The command-line simulator runs self-contained images.

## Verification

Run `make test-s390x` for instruction encoding, object, execution, literal
and linker checks. `make test-s390x-link` compares a two-file Linux program
with a host build and exercises LLVM-assembled objects when `llvm-mc` is
available. It also checks the z/OS parameter list, EBCDIC arguments, stack,
cross-object calls, register preservation and side-deck binding under
`tests/s390x_sim.py`. These tests exercise the emitted instructions in the
interpreter. Native z/OS execution remains unverified.

## Not implemented yet

* Standalone floating-point `printf` formatting.
* SIMD/vector facility, 128-bit integers, inline assembly, TLS.
* Register allocation (spill-all only).
* Linux dynamic linking (`PT_INTERP`, PLT/GOT and `__libc_start_main`).
  Use `-c` with a Linux s390x toolchain for libc.
* Native z/OS GOFF, XPLINK, Language Environment startup and DLL loading.
