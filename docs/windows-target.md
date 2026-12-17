# Windows targets

CFabric cross-compiles **x86-64 Windows** (`PE32+`), **ARM64 Windows**
(`PE32+`) and **IA-32 Windows** (`PE32`) from macOS or Linux. The compiler
itself remains a POSIX host tool; these targets are output-only, so Windows
images and objects are validated with `llvm-readobj` and, when a matching
runner is available, executed under Wine.

```sh
# Single translation unit -> PE32+ console executable
./cfabric --target=x86_64-windows --exe -o hello.exe hello.c

# Relocatable COFF object for an external linker
./cfabric --target=x86_64-windows -c -o hello.obj hello.c

# Separate compilation + in-process link -> one PE image
./cfabric --target=x86_64-windows --link -o app.exe a.c b.c

# Cross-architecture targets
./cfabric --target=aarch64-windows --exe -o hello-arm64.exe hello.c
./cfabric --target=i386-windows --exe -o hello-i386.exe hello.c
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

- Only PE/COFF executable, DLL and relocatable-object output is supported for
  Windows; CFabric itself still runs on a POSIX host, not as a native
  `cfabric.exe`.
- ARM64 Windows images are covered by structural PE/COFF tests on the POSIX
  hosts (there is no practical Windows ARM64 user-mode runner in this test
  environment). IA-32 images are additionally executed under Wine when the
  installed Wine provides 32-bit/WoW64 support; otherwise those execution
  checks skip cleanly after the structural checks pass.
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

`make test-windows` runs `tests/linker/test_windows_target.py` (x86-64) and
`tests/linker/test_windows_other_targets.py` (ARM64 and IA-32). The suites
always check PE/COFF structure with `llvm-readobj`:

- **x86-64**: varargs, mixed integer/FP arguments, globals and initializers,
  qsort callbacks, heap allocation, large stack frames, COFF objects, a
  two-TU `--link` build, and DLL host execution under Wine when available.
- **ARM64**: `--exe`, `-shared` DLL exports, `-c` COFF relocations/symbols and
  two-TU `--link` structure.
- **IA-32**: `--exe`, `-shared` DLL exports and base relocations, `-c` COFF
  relocations/symbols, two-TU `--link`, and Wine execution of executables and a
  `LoadLibraryA`/`GetProcAddress` DLL host when Wine supports WoW64. If the
  available `wine`/`wine64` cannot run 32-bit images, the script reports a
  structure-only skip for execution instead of failing the structural gate.

There is no automated Windows ARM64 runtime boot in the default suite: the
ARM64 checks validate the PE32+/COFF layout and imports/exports structurally,
and the test output explicitly reports that execution was skipped.
