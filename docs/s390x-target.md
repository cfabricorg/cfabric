# s390x target (IBM z/Architecture)

CFabric emits big-endian LP64 s390x code for two system conventions:

| `--target=` | Output | ABI |
| :--- | :--- | :--- |
| `s390x-linux` (default with `--arch=s390x`) | ELF64 executable or `-c` object | Linux SysV s390x |
| `s390x-zos` | ELF64 `-c` object | z/OS UNIX, non-XPLINK OS linkage |

`--arch=s390x`, `--arch=s390`, `--arch=systemz` and
`--target=s390x-ibm-zos` are accepted aliases.

## Backend shape

The backend is a spill-all emitter (`src/arch/bitstream_s390x.c`): every wire
lives in an 8-byte frame slot off `%r11`.  `%r0`/`%r1` and `%r2`-`%r5` are the
scratch registers and `%r2`-`%r6` carry arguments; no callee-saved register is
touched, so there is no register-allocation pass yet.

* `%r15` stack pointer, `%r11` frame pointer, `%r14` return address.
* `%r2`-`%r6` integer arguments (five), further arguments at `0(%r15)`.
* `%r2` result.
* The five argument registers are homed in a contiguous 40-byte block that
  sits immediately below the incoming stack arguments, so `va_list` is a plain
  pointer into registers-then-stack and no register-save record is needed.

Every address is materialised through an 8-byte literal pool appended to the
text: `LARL` + `LG`. `LARL` is resolved by the emitter once the pool position
is known, and each pool slot carries exactly one `R_390_64` relocation in
object mode. Calls are `BRASL` and become `R_390_PLT32DBL` relocations.

The instruction encoders live in `src/arch/s390x_enc.c`.
`tests/test_s390x_enc.py` diffs them byte-for-byte against `llvm-mc` for
`s390x-linux-gnu` (51 encodings).

## Linux images

`cfabric --arch=s390x prog.c -o prog` writes a static ELF64 `ET_EXEC`:

* `PT_LOAD` text (R+X: a 256-byte entry stub, code, string pool) and data
  (R+W: the `g_cf.data_arena` image).
* The `_start` stub reads `argc`/`argv`/`envp` from the initial stack, runs the
  initializer core when one exists, calls `main`, then issues
  `exit_group(248)`.
* There is no interpreter and no libc. `putchar`, `getchar`, `write`, `read`,
  `exit`, `_exit` and `abort` are lowered to Linux s390x syscalls; any other
  external call is rejected with a diagnostic pointing at `-c`.

`-c` writes an `ET_REL` object with `.text`, `.rodata`, `.data`,
`.rela.text`, `.rela.data`, `.symtab`, `.strtab` and `.shstrtab` for a real
s390x toolchain. Global initializers are applied to `.data` (byte-swapped) or
emitted as `R_390_64` relocations when they name a string, object, function or
label.

## z/OS

`--target=s390x-zos -c` emits an ELF64 relocatable object using non-XPLINK OS
linkage. A standalone z/OS image is not emitted: z/OS has no Linux-style
`_start`/stack, and a program needs the z/OS C runtime (`CEESTART`, the
save-area chain and the runtime stack). Link the object on z/OS with the C
runtime instead.

* External calls build an `%r1` parameter list of 8-byte argument addresses
  with bit 0 set on the last entry, and keep a 72-byte save area at `%r13`
  inside the frame. The result comes back in `%r15`.
* `-c` exports `main` through a small OS-linkage wrapper (parameter list in
  `%r1`, `argc`/`argv`/`envp` extracted from it, result in `%r15`), so the
  z/OS C runtime can start the program. The wrapper establishes `%r15` from
  a 1 MiB static stack in `.bss`, because OS linkage has no stack-pointer
  register. Other exported functions use the internal `%r2`-`%r6` convention.
* Around an external call the wrapper keeps our `%r15` stack pointer in the
  frame, because OS linkage returns in `%r15` and does not preserve it.
* Narrow character and string literals are translated at lex time to
  EBCDIC (IBM-1047, the z/OS UNIX execution character set): `'A'` becomes
  0xC1, `'\n'` becomes 0x15, and `"Hello, world!"` lands in `.rodata` as
  `C8 85 93 93 96 6B 40 A6 96 99 93 84 5A`. Character arrays and scalar
  `char` initializers in `.data` therefore get EBCDIC bytes too.
* Wide strings (`L"..."`, `u"..."`, `U"..."`) keep their UTF encoding, and
  symbol names in the ELF string table stay ASCII, as z/OS expects.
* Non-XPLINK OS linkage passes a fullword `int` as the address of a 4-byte
  word; CFabric points narrow scalar parameters at the low half of their
  big-endian 8-byte staging slot, while pointers and 64-bit values use the
  whole slot.

XPLINK linkage, the `CEESTART`/`EDCXPRLG` environment prologue and z/OS DLL
resolution are not implemented; z/OS output currently targets non-XPLINK
program linkage and object files for the z/OS linker.

## Verification

`tests/s390x_sim.py` is a compact interpreter for the emitted instruction
subset and the Linux syscalls used by the stub. `tests/test_s390x_image.py`
compiles five programs (integer arithmetic, recursion/7 arguments, dense
switches and loops, bitfields/unions/strings, variadic `va_list`) natively and
with CFabric, then compares exit status and `putchar` output under the
interpreter. `tests/test_s390x_object.py` parses the object file and checks the
machine, sections, symbols, `R_390_PLT32DBL`/`R_390_64` relocations and the
EBCDIC conversion.

No `qemu-s390x` user-mode build exists for macOS hosts, so runtime coverage is
interpreter-based. Linux images also boot in a real kernel/rootfs with the same
instructions; z/OS output needs a z/OS system for final validation.

## Not implemented yet

* Floating point (f32/f64 arithmetic, conversions, `printf` of floats).
* SIMD/vector facility, 128-bit integers, inline assembly, TLS.
* Atomics (`CS`/`CSG`, `LAAG`, ...): `OP_ATOMIC_*` is rejected.
* Register allocation (spill-all only).
* Dynamic linking (`PT_INTERP`, PLT/GOT, `__libc_start_main`); the object
  output is the supported way to use libc today.
* z/OS XPLINK and the EBCDIC translation of character constants outside the
  string pool.
