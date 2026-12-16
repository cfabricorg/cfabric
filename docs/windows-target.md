# Windows x64 target

CFabric cross-compiles **x86-64 Windows** (`PE32+`) from macOS or Linux. The
compiler itself remains a POSIX host tool; this target is output-only, so
Windows executables are validated with `llvm-readobj` and (when available)
executed under Wine.

```sh
# Single translation unit -> PE32+ console executable
./cfabric --target=x86_64-windows --exe -o hello.exe hello.c

# Relocatable COFF object for an external linker
./cfabric --target=x86_64-windows -c -o hello.obj hello.c

# Separate compilation + in-process link -> one PE image
./cfabric --target=x86_64-windows --link -o app.exe a.c b.c
```

`--os=windows` is equivalent when combined with `--arch=x64`. The default
output names are `a.exe` for executables and `<source>.obj` for `-c`.

## ABI and data model

The Windows target follows the Microsoft x64 ABI:

- **LLP64**: `long` is 32-bit; pointers, `size_t`, `ptrdiff_t` and `intptr_t`
  are 64-bit; `wchar_t` is 16-bit. `long double` is 64-bit (Microsoft's
  ABI), not the x87 80-bit type SysV x86-64 uses.
- Arguments use four positional slots (`rcx`/`rdx`/`r8`/`r9` for integers,
  `xmm0`–`xmm3` for floating point), a 32-byte shadow area, and stack
  arguments starting at `[rsp+32]`.
- Variadic floating-point arguments are duplicated into their positional GPR
  slots for `va_arg`.
- Callee-saved GPRs: `rbx`, `rbp`, `rdi`, `rsi`, `r12`–`r15`. CFabric's PnR
  excludes `rdi`/`rsi` from scratch pools on this target.
- Frames larger than 4 KiB touch the stack guard page one page at a time.

## Runtime surface

Generated executables import only from `ucrtbase.dll` and `kernel32.dll`.
The PE writer builds the import directory and one `jmp [rip+iat]` thunk per
extern, so no Windows SDK is needed to produce an `.exe`.

The virtual headers describe the UCRT ABI directly (the compiler host does not
have Windows headers available): `stdio.h`, `stdlib.h`, `string.h`, `ctype.h`,
`errno.h`, `time.h`, `math.h`, `stdint.h`, `stddef.h`, `inttypes.h`,
`limits.h`, `wchar.h`, `fcntl.h`, `sys/types.h` and `sys/stat.h`.

POSIX-only headers are rejected for this target instead of injecting a host
layout.

### Testing note

Wine's built-in UCRT currently exports the `printf` family as stubs. Set
`CF_WIN_MSVCRT=1` while compiling test binaries to import those functions from
`msvcrt.dll`, which Wine implements fully:

```sh
CF_WIN_MSVCRT=1 ./cfabric --target=x86_64-windows --exe -o test.exe test.c
wine test.exe
```

This switch only changes the import library selected in the generated image.

## Linking and object files

- `-c` emits a COFF object with `.text`, `.rdata`, `.data`, a COFF symbol
  table, and `IMAGE_REL_AMD64_ADDR64` relocations for absolute addresses.
- `--link` compiles each TU in-process and emits a single PE image. External
  symbols defined by another TU resolve through the link table; the rest
  become PE imports.
- Global initializers run from the PE entry stub before `main`.
- `-shared -o out.dll single.c` emits a PE32+ DLL exporting every non-static
  function and global, with an export directory and base relocations so the
  loader can relocate it. `--link -shared -o out.dll a.c b.c` links multiple
  translation units into one DLL; both are in-process builds with no external
  linker.

## Limitations

- Windows x64 only; IA-32/`PE32` is not a supported target.
- `cfabric.exe` is not a supported host. This is a cross-compilation target.
- Fixed image base (`0x140000000`) with ASLR disabled; there is no base
  relocation table.
- The PE entry stub calls `main(0, NULL)`; command-line argument decoding is
  not implemented yet.
- No `.pdata`/`.xdata` unwind records. Normal calls and returns work, but
  SEH, C++ exceptions and `setjmp`/`longjmp` through generated frames are not
  supported.
- `-c` materializes C99 constant global initializers directly in `.data`
  (scalar values and `ADDR64` relocations for pointers); the PE path also runs
  its initializer cores from the entry stub.
- The parallel loop runtime (`--parallel`) is not emitted for Windows yet.
- Win32 API headers (`<windows.h>`), COM, sockets and other Windows-specific
  FFI surfaces are out of scope for this milestone.

## Tests

```sh
make test-windows
```

The suite always checks PE/COFF structure with `llvm-readobj`. If `wine` is
installed it also executes the generated programs. The tests cover varargs,
mixed integer/FP arguments, globals and initializers, qsort callbacks, heap
allocation, large stack frames, the LLP64 data model, COFF objects and a
two-TU `--link` build.
