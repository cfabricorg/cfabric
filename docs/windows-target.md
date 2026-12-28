# Windows targets

CFabric cross-compiles **x86-64 Windows** (`PE32+`), **ARM64 Windows**
(`PE32+`) and **IA-32 Windows** (`PE32`) from macOS or Linux. The compiler
itself can also be built as a Windows x86-64 executable: `cfabric.exe` and
`cfpkg.exe` form a self-hosted C/x86 kernel toolchain that runs under Wine on
Linux (and on Windows itself), so a Linux kernel can be built from a Windows
host with no external compiler, assembler, linker, make, shell, awk or
binutils. Windows images and objects are validated with `llvm-readobj` and,
when a matching runner is available, executed under Wine.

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
It covers the full stdio family: UCRT stdio also faults without CRT startup
(which CFabric PE images never run), while the msvcrt implementations
initialize lazily. `snprintf` is excluded regardless: both DLLs' entry
points require the CRT security cookie, so programs that need it on
Windows should format through `vsnprintf` or their own implementation
(cfpkg ships `cfpkg_win_snprintf` in `tools/cfpkg/util.c` for this).

PE executables receive the real `argc`/`argv`: the entry stub tokenizes
`GetCommandLineA` into `.data` buffers itself (the UCRT
`__p___argc`/`__p___argv` accessors fault without CRT startup). Quoting
follows the usual Windows rules (double quotes group, `\"` is a literal
quote); backslash handling before a closing quote is simplified.

`cfpkg` itself cross-compiles with CFabric
(`cfabric --target=x86_64-windows --link` over `tools/cfpkg/*.c` +
`src/lsp/json.c`) and its kernel tools (`inat-tables`, `crc32table`,
`capflags`, `cpustr`, `objcopy-strip`, `ld-r`, `relocs`, `gzip`) run
under Wine with byte-identical outputs.

## Windows-hosted toolchain

`src/host_win32.c` supplies the small POSIX host surface the compiler uses
(anonymous virtual-memory mapping and protection, file/path helpers, a
`FindFirstFileA` directory shim, dynamic loading, time/memory helpers, and
single-threaded process/TLS fallbacks). The compiler is therefore built by
CFabric itself as a Windows PE image, without MinGW, MSVC or Windows SDK
headers:

```sh
make windows-host
CF_WIN_MSVCRT=1 wine build/windows-host/cfabric.exe --version
CF_WIN_MSVCRT=1 wine build/windows-host/cfpkg.exe --version
make test-windows-host       # smoke + self-hosted relink under Wine
```

`CF_WIN_MSVCRT=1` makes the built compiler and its generated PE programs import
the Wine-implemented `msvcrt.dll` stdio family; the Makefile sets it for the
Windows-host build and test targets. The self-hosted compiler keeps the C
frontend, assembler and x86/x86-64 emitters/object/PE writers; the other
frontends, checked C, ARM64 Windows output and `libcfabric` remain host-only.
Fork-based parallel pools degrade to sequential child processes, and `watch`
mode runs builds in-process instead of fork-isolated.

A Linux kernel builds end-to-end from the Windows-hosted toolchain with:

```sh
CF_WIN_MSVCRT=1 wine build/windows-host/cfpkg.exe kernel linux build \
    Z:/path/to/configured/linux
```

See `docs/linux-kernel-boot.md` for validation details.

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

### Runtime checks under Wine

`tests/linker/test_windows_target.py` executes x86-64 images with `wine` or
`wine64` when available. `tests/linker/test_windows_other_targets.py` probes
the installed Wine by running an IA-32 executable:

- A 64-bit-only Wine installation cannot load 32-bit PE images, so the suite
  still validates the IA-32 PE32/COFF structure and reports a clean
  execution `[SKIP]` instead of failing.
- On Debian/Ubuntu, install 32-bit/WoW64 support with:

  ```sh
  sudo dpkg --add-architecture i386
  sudo apt-get update
  sudo apt-get install -y wine64 wine32
  ```

  The Linux CI `windows-target` job does this on a best-effort basis; when the
  runner's repositories provide `wine32`, the IA-32 executable, multi-TU and
  `LoadLibraryA`/`GetProcAddress` DLL host checks run explicitly. If the
  package is unavailable, the warning and skip explain why execution did not
  run while structure checks still pass.

Set `CF_WINE=/path/to/wine` to select a specific Wine binary for either suite.

### Optional Windows ARM64 execution under QEMU

Automated CI validates Windows ARM64 images structurally with `llvm-readobj`
(there is no Windows ARM64 user-mode runner on the default POSIX runners).
To execute an image locally, boot a licensed Windows ARM64 VM under QEMU with
EDK2 AArch64 firmware (for example `qemu-system-aarch64 -M virt -cpu max
-bios edk2-aarch64-code.fd ...` with a Windows ARM64 installation or cloud
image, and a way to copy the test executable in such as an ISO or virtio
share). Then point the suite's opt-in hook at a wrapper that copies and runs
the executable inside the guest and prints its stdout:

```sh
CF_WIN_ARM64_RUNNER="python3 tools/run_windows_arm64_vm.py" \
CF_WIN_ARM64_IMAGE=/path/to/windows-arm64.qcow2 \
CF_WIN_ARM64_BIOS=/path/to/edk2-aarch64-code.fd \
CF_WIN_ARM64_SSH_KEY=$HOME/.ssh/cfabric_win_arm64 \
python3 tests/linker/test_windows_other_targets.py
```

`tools/run_windows_arm64_vm.py` is the ready-to-use QEMU wrapper. It boots
the supplied image with EDK2 AArch64 firmware, waits for OpenSSH Server,
copies the executable to `C:/Windows/Temp`, runs it, and forwards its stdout
and exit status. The Windows ARM64 image must already have OpenSSH Server
enabled with the configured public key in the user's `authorized_keys`
(`CF_WIN_ARM64_USER`, default `cfabric`). Optional variables include
`CF_WIN_ARM64_VARS`, `CF_WIN_ARM64_SSH_PORT`, `CF_WIN_ARM64_MEMORY`,
`CF_WIN_ARM64_SMP`, `CF_WIN_ARM64_QEMU_ARGS` and `CF_WIN_ARM64_BOOT_TIMEOUT`.
The wrapper exits 77 when the image, firmware, QEMU or SSH tools are absent;
the suite treats that as a clean `[SKIP]`. Without any runner hook the check
also reports `[SKIP]` after the structural PE/COFF checks pass.

The suite invokes `<runner> <path-to-arm64.exe>` and expects exit status 0
and stdout `hi 42 3.50\n`. The Windows ARM64 image, firmware and license are
not bundled or downloaded by the test suite.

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
  The Linux CI job installs `wine32` on a best-effort basis (see above) so
  IA-32 execution runs explicitly when WoW64 is available. When Wine is
  available the IA-32 checks also execute a program using `qsort`, `malloc`,
  `strcpy`, and `free` to exercise additional CRT calls.

There is no automated Windows ARM64 runtime boot in the default suite: the
ARM64 checks validate the PE32+/COFF layout and imports/exports structurally,
and the test output explicitly reports that execution was skipped. The
optional `CF_WIN_ARM64_RUNNER` hook above lets a local QEMU Windows ARM64
harness execute the same executable without changing the suite.
