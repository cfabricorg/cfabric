# Intel 8086 / MS-DOS target

`cfabric --arch=8086` compiles the 16-bit integer C subset to **MS-DOS
real-mode images**: flat `.COM` binaries loaded at `CS:0100` with
`CS = DS = ES = SS`, and small-model MZ `.EXE` files with separate code and
data/stack segments. Both run in DOSBox, DOSBox-X, DOSBox Staging, FreeDOS,
or any other real-mode DOS. The default instruction level is the 80386
(`--cpu=386`, including 8087/387 floating point); `--cpu=8086` restricts the
integer encoder to strict 8086 instructions.

```sh
./cfabric --arch=8086 -o hello.com examples/hello_8086.c
./cfabric --arch=8086 -o hello.exe examples/hello_8086.c
./cfabric --arch=8086 --cpu=8086 -o retro.com examples/hello_8086.c

# DOSBox classic
dosbox -c "mount c ." -c "c:" -c "hello.com" -c "exit"
```

The output format is chosen from the `-o` extension: `.com` (or any other
name) writes a flat `.COM` image; `.exe` writes an MZ executable.

`--arch=i8086`, `--arch=msdos`, `--arch=dos16`, `--target=i8086-msdos` and
`--target=msdos` are aliases.

## Data model

The target is **ILP16**: `char` is 8 bits, `short`, `int` and pointers are 16
bits, `long` is 32 bits, `enum` is 16 bits when it fits and widens to 32-bit
`long`/`unsigned long` when needed. `size_t`, `ptrdiff_t`, `intptr_t` and
`wchar_t` are 16 bits. Struct alignment is 2 for 16/32-bit members.

Wide integers (`long`) are lowered by the shared frontend to a 4-byte object
made of two native 16-bit limbs (the same multi-word mechanism ILP32 targets
use for 64-bit integers). A `long` value in the IR is the address of its
object; calls pass the two limbs on the stack and return them in `DX:AX` (the
canonical DOS C ABI). Globals of type `long` are stored little-endian, and
struct fields/locals/arrays alias them naturally.

Integer arithmetic operates on the native 16-bit IR word. The backend also
supports 80386 instructions at the default level (setcc comparisons,
immediate shifts, the x87 instruction set) and falls back to strict 8086
forms for `--cpu=8086`.

Not yet supported: 64-bit integers (`long long`, `int64_t`), far pointers and
large/huge memory models.

## `.COM` image layout and startup

A program that writes constant text and exits can use
[direct console output](dos32-target.md#typescript-and-console-output).
For example, `./cfabric --arch=8086 --cpu=8086 -o hello.com examples/ts/hello.ts`
writes a 28-byte file. It starts at offset `0x100` and uses five instructions.

For other programs the normal startup uses the stack set by DOS, clears
the direction flag, calls `main` and exits with `INT 21h` function 4Ch.
This takes eight bytes. The writer emits zero-fill and initializer code
only as needed. The startup length determines the compiled code origin.
String and global offsets are patched after the code size is known.

When `main` takes arguments, the loader parses the command tail at
`PSP:0x80`. It reserves 192 bytes in memory for 16 near pointers and
token storage. `argv[0]` is empty, quotes group spaces, and up to 14
arguments precede a null pointer. The image and optional argument area
must leave 4 KiB for the stack in the 64 KiB segment.

## MZ `.EXE` layout

The direct console path adds a 32-byte MZ header and two instructions
to set `DS = CS`. Other MZ images use the small model. Code starts at
offset zero of the load segment. The next paragraph after code contains
a reserved null word, the string pool, globals and an 8 KiB stack.
DOS initializes `SS` to that segment. Startup copies `SS` into `DS`
and `ES` and preserves the original PSP segment when arguments are needed.
The optional argument area sits above the initial stack pointer.
The MZ header reserves the omitted zero-initialized data, stack and
argument storage. Neither format needs relocations.

## Runtime (MS-DOS + embedded C library)

Console primitives are wired directly to `INT 21h`:

| C declaration | DOS function |
| --- | --- |
| `puts(const char *)` | Shared assembly wrapper for a string followed by CRLF |
| `putchar(int)` / `putch` / `fputc` | `AH=02h` write character in `DL` |
| `getchar()` | `AH=01h` read character with echo |
| `getch()` / `_getch()` | `AH=08h` read character without echo |
| `exit(status)` / `_exit` / `_Exit` / `dos_exit` | `AH=4Ch` terminate with `AL` |

File primitives are also wired to `INT 21h` and exposed to the runtime:

| Primitive | DOS function |
| --- | --- |
| `dos_open(path, mode)` | `AH=3Dh` |
| `dos_creat(path, attr)` | `AH=3Ch` |
| `dos_close(fd)` | `AH=3Eh` |
| `dos_read(fd, buf, count)` | `AH=3Fh` |
| `dos_write(fd, buf, count)` | `AH=40h` |
| `dos_lseek(fd, offset16, origin)` | `AH=42h` (16-bit offsets) |
| `dos_unlink(path)` | `AH=41h` |
| `dos_rename(old, new)` | `AH=56h` |

On DOS errors (carry set) the primitives return `-1`.

When the program names a libc facility, the compiler appends the relevant
groups of a self-contained C runtime (`src/runtime/dos/dos_rt.c`, generated
into `src/frontend/c/dos_runtime_unit.inc`) to the translation unit and
compiles it through the same backend. Groups are selected by name so small
programs do not pay for unused runtime code:

- **stdio formatting**: `printf`, `vprintf`, `sprintf`, `vsprintf`,
  `snprintf`, `vsnprintf`, `fprintf`, `vfprintf`, `puts`, `%d %i %u %o %x %X
  %c %s %p %ld %lu %lo %lx %lX %f %F %e %E %g %G` with `-`, `0`, `+`, space,
  `#`, width and precision.
- **FILE handles**: `fopen` (`r`, `w`, `a`), `fclose`, `fread`, `fwrite`,
  `fgetc`, `fputc`, `fgets`, `fputs`, `feof`, `ferror`, `clearerr`, `fflush`,
  `fseek`, `ftell`, `rewind`, `remove`, `rename`, `stdin`, `stdout`, `stderr`
  (up to 8 open files; DOS handles already include console handles 0–2).
- **string.h**: `strlen`, `strcpy`, `strncpy`, `strcat`, `strncat`, `strcmp`,
  `strncmp`, `strchr`, `strrchr`, `strstr`, `memcpy`, `memmove`, `memset`,
  `memcmp`, `memchr`.
- **ctype.h**: `isdigit`, `islower`, `isupper`, `isalpha`, `isalnum`,
  `isspace`, `isblank`, `iscntrl`, `isprint`, `isgraph`, `ispunct`, `isxdigit`,
  `tolower`, `toupper`.
- **stdlib.h**: `malloc`, `calloc`, `realloc`, `free` (a 12 KiB static heap
  with splitting and coalescing), `atoi`, `atol`, `labs`, `qsort`, `srand`,
  `rand`, `abort`, `exit`.
- Standard headers are provided by a DOS-specific virtual header set
  (`stdio.h`, `stdlib.h`, `string.h`, `ctype.h`, `stdint.h`, `stddef.h`,
  `stdbool.h`, `limits.h`, `stdarg.h`, `inttypes.h`, `assert.h`, `float.h`,
  `stdalign.h`, `stdnoreturn.h`).

Variadic calls follow 16-bit cdecl: `float` promotes to `double`, `char`/`short`
promote to `int`, `long` occupies two words, `double` four words; `va_list`
is a 16-bit pointer into the stack argument area.

## Floating point (x87)

The default `--cpu=386` target uses the 8087/387 instruction set for `float`
(32-bit) and `double` (64-bit): arithmetic, negation, `fabs`, `sqrt`, `floor`,
comparisons (including unordered/NaN behavior), ternary selection, `int`/
`unsigned`/`long`/`unsigned long` conversions (including float→signed long),
function arguments/returns on the x87 stack, local/global/array/struct storage
and `printf` `%f`/`%e`/`%g`. `long double` is treated as `double`.

Known formatting edge cases: `%f` for magnitudes at or above 2^32 falls back
to exponent form; `%g` does not trim trailing fractional zeros; `%e` uses
straight truncation rather than round-to-nearest for the final digit.

## Limits and testing

- `float`/`double` require an 8087/387-compatible FPU (or emulator support);
  `--cpu=8086` still emits x87 instructions for floating point.
- No 64-bit integers, far pointers, huge memory model, or multi-segment
  allocations; the runtime heap is a static 12 KiB array.
- Stack frames are limited to 32 KiB (16-bit `BP`-relative displacements).
  Each value slot is 8 bytes so doubles and wide-integer temporaries fit.
- Arrays larger than 64 KiB cannot be addressed with `size_t` = 16 bits.
- `_Atomic`, threads and SIMD are unavailable.

```sh
make test-8086-emu      # real-mode QEMU boot shim (COM, O2 + O0 + strict 8086)
make test-8086-dosbox   # same programs as .COM and .EXE under DOSBox
make test-8086          # both
make 8086-example
```

`tests/backends/8086/test_8086_emu.py` places each `.COM` on a 1.44 MB floppy
behind `tests/backends/8086/i8086_dos_boot.asm`, installs a minimal `INT 21h`
handler on COM1 (including a fixed PSP command line ` alpha beta`) and runs
under `qemu-system-i386`. `test_8086_dosbox.py` mounts a temporary directory
as `C:`, checks the MZ header, runs both `.COM` and `.EXE` with redirected
output, and covers long arithmetic, floats, runtime printf/string/file I/O,
command-line arguments, and a ~70 KiB `.EXE` whose code and data exceed one
64 KiB segment.

## See also

For 32-bit protected-mode MS-DOS MZ images (`--target=i386-dos`, no DPMI
host required), see [`docs/dos32-target.md`](dos32-target.md).

The Z80, 6502, 68000 and PDP-11 backends follow the same design: a small
per-target encoder, an emitter, and an image writer with a `--arch` dispatch
in `src/main.c`. The 8086 emitter is modelled on `bitstream_68k.c`; see
[`docs/68k-targets.md`](68k-targets.md) for the frame and fixup strategy it
shares.
