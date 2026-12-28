# Windows targets

CFabric cross-compiles **x86-64 Windows** (`PE32+`), **ARM64 Windows**
(`PE32+`) and **IA-32 Windows** (`PE32`) from macOS or Linux. The compiler
itself can also be built as a Windows x86-64 executable: `cfabric.exe` and
`cfpkg.exe` form a self-hosted C/x86 toolchain that runs under Wine on Linux,
through WSL interop on WSL, and natively on Windows. It can emit Windows
PE/COFF outputs and cross-compile Linux x86-64/i386 objects and images,
including a complete bootable Linux x86-64 kernel, with no external compiler,
assembler, linker, make, shell, awk or binutils on the Windows side. Windows
images and objects are validated with `llvm-readobj` and, when a matching
runner is available (Wine or WSL interop), executed natively.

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

By default generated executables import only from `ucrtbase.dll` and
`kernel32.dll`; with `CF_WIN_MSVCRT=1` the stdio/time entry points come from
`msvcrt.dll` instead (see the testing note below). The PE writer builds the
import directory and one `jmp [rip+iat]` thunk per extern, so no Windows SDK
is needed to produce an `.exe`.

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
initialize lazily. With the switch, `stdin`/`stdout`/`stderr` are expanded
through msvcrt's `__iob_func()` array (three adjacent 48-byte `FILE` records
on x64). `cfpkg` does not rely on the CRT `snprintf` under Wine; it uses its
own `cfpkg_win_snprintf` (`tools/cfpkg/util.c`) because those entry points can
fault without CRT startup in CFabric PE images.

When launching a .exe from WSL through its `WSLInterop` binfmt handler, WSL
does not forward arbitrary environment variables by default. Add
`CF_WIN_MSVCRT` to `WSLENV` (plain, without a path-translation suffix):
`WSLENV=CF_WIN_MSVCRT CF_WIN_MSVCRT=1 ./hello.exe`. Pass Windows paths
(`wslpath -w`) to Windows programs, not Wine's `Z:` paths. Files created by a
Windows process on a WSL ext4 path do not carry Unix execute bits; `chmod +x`
a generated `.exe` before running it directly from WSL (the test suite does
this automatically).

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
make test-windows-host       # smoke + self-hosted relink (Wine or WSL interop)

# WSL without Wine: invoke the PE executables directly
WSLENV=CF_WIN_MSVCRT CF_WIN_MSVCRT=1 build/windows-host/cfabric.exe --version
WSLENV=CF_WIN_MSVCRT CF_WIN_MSVCRT=1 build/windows-host/cfpkg.exe --version
```

`make windows-host` runs on Linux or macOS: the native cfabric first builds
itself, then cross-links the two PE32+ binaries
(`build/windows-host/cfabric.exe`, about 21 MB, and
`build/windows-host/cfpkg.exe`, about 2.2 MB). Both are self-contained Windows
x86-64 executables and can be copied to a Windows machine; they need no
MinGW, MSVC, Windows SDK, make or Wine there. The Makefile passes
`CF_WIN_MSVCRT=1` when linking them so their own stdio imports use
`msvcrt.dll` under Wine. Keep setting `CF_WIN_MSVCRT=1` at run time: it also
selects msvcrt for any PE images the compiler produces, including the
`conmakehash.exe` helper that the Linux kernel pipeline builds and runs.

The self-hosted compiler keeps the C frontend, assembler, x86/x86-64
emitters/object/PE writers, internal linker and cfpkg; the other language
frontends (including QASM), checked C/micro, ARM64 Windows output and
`libcfabric` remain host-only. Fork-based parallel pools degrade to sequential
child processes, `watch` mode runs builds in-process instead of fork-isolated,
and Windows-hosted kernel builds run their TUs serially (`-jN` is accepted for
CLI compatibility but does not add concurrency).

`make test-windows-host` uses Wine when `wine`/`wine64` (or `$CF_WINE`) is
available and otherwise runs the same tests natively through WSL interop when
`/proc/sys/fs/binfmt_misc/WSLInterop` is enabled.

### Building a Linux kernel from Windows

`cfpkg kernel linux build` is make-free and self-contained, so a Windows x86-64
host can run the entire Linux 6.12 x86-64 image pipeline: `.config` parsing,
generated headers and host tools, main-kernel/vDSO/realmode/compressed/setup
C and assembly TUs, archives, kallsyms, linker-script links and `bzImage`
assembly. No `make`, shell, `gcc`, `awk`, `ld`, `objcopy`, `ar`, `bc` or other
host tool is invoked. The Windows side needs only the Linux source tree with
its `.config`, the two CFabric executables, and Windows (or Wine on Linux).

#### 1. Build the Windows-hosted executables

Bootstrap on Linux or macOS:

```sh
make windows-host
# build/windows-host/cfabric.exe and build/windows-host/cfpkg.exe
```

Copy the pair to the Windows machine if the build itself is not under Wine.
`cfpkg.exe` looks for `cfabric.exe` beside itself, then `$CFABRIC`, then
`PATH`; `make windows-host` already places them together.

#### 2. Prepare a writable Linux source tree

The tree must be a Linux 6.12 x86-64 source tree with a `.config` already
present: `cfpkg kernel linux build` does not run Kconfig or make, and it writes
generated headers and objects in-tree. A `.config` produced by a normal Linux
Kconfig run is fine; no kbuild-generated files are required. The pipeline:

- requires `CONFIG_X86_64=y` and rejects other architectures;
- needs `CONFIG_SMP=n`: the percpu headers for SMP use `__seg_gs`
  named-address-space accesses whose segment-displaced codegen is not
  implemented;
- rejects a non-empty `CONFIG_INITRAMFS_SOURCE` (the reference test uses an
  external QEMU `-initrd`);
- for booting an ELF `/init`, needs `CONFIG_BLK_DEV_INITRD`,
  `CONFIG_BINFMT_ELF`, `CONFIG_DEVTMPFS` and `CONFIG_DEVTMPFS_MOUNT` enabled;
- may leave `CONFIG_OBJTOOL`/`CONFIG_X86_KERNEL_IBT` on; objtool and the
  sorttable pass are skipped by this pipeline as on POSIX hosts.

Start from a fresh source copy or remove stale kbuild artifacts, then restore
the saved config:

```sh
cp -a /path/to/linux-6.12 /tmp/opencode/linux-win
make -C /tmp/opencode/linux-win mrproper
cp /path/to/reference.config /tmp/opencode/linux-win/.config
```

On a Windows-only machine, extract a clean source tarball and copy `.config`
into it. Every run regenerates headers and autoconf files, so a clean build
recompiles all TUs (about 695 on the reference config); do not rely on mtime
incremental skipping.

#### 3. Run the build

Under Wine on Linux, map the source path into Wine's `Z:` drive (`Z:` is the
host `/`; `winepath -w /path` prints the Windows form):

```sh
export CF_WIN_MSVCRT=1
export WINEDEBUG=-all
wine build/windows-host/cfpkg.exe kernel linux build \
    Z:/tmp/opencode/linux-win
```

On native Windows, run the pair from `cmd.exe` (or from WSL through interop,
forwarding the environment and passing a Windows path):

```bat
set CF_WIN_MSVCRT=1
build\windows-host\cfpkg.exe kernel linux build C:\work\linux-6.12
```

```sh
# From WSL, no Wine: stage the tree on the Windows filesystem for speed.
export WSLENV=CF_WIN_MSVCRT
export CF_WIN_MSVCRT=1
build/windows-host/cfpkg.exe kernel linux build 'C:\work\linux-6.12'
```

or PowerShell:

```powershell
$env:CF_WIN_MSVCRT = "1"
.\build\windows-host\cfpkg.exe kernel linux build C:\work\linux-6.12
```

`cfpkg.exe` resolves the sibling `cfabric.exe` from its own module path, so it
still works when a launcher (including WSL interop) passes only the basename as
`argv[0]`.

`--dry-run` enumerates the TUs without writing anything; `-jN` is accepted but
serial on Windows; `CFPKG_KERNEL_TIMING=1` prints per-phase timing.
Reproducible-build variables (`SOURCE_DATE_EPOCH`, `KBUILD_BUILD_TIMESTAMP`,
`KBUILD_BUILD_VERSION`, `KBUILD_BUILD_USER`, `KBUILD_BUILD_HOST`) work as on
POSIX hosts, with the defaults pinned to build `#1`, epoch timestamp and
`cfabric@reproducible`. Paths with spaces are quoted when `cfpkg.exe` spawns
`cfabric.exe`.

A successful build ends with:

```
cfpkg kernel: compiled 695 TUs (0 skipped up-to-date, 0 failed)
cfpkg kernel: bzImage built
```

The log is very large (hundreds of megabytes on the reference tree) because
kernel headers produce millions of non-fatal `warning: ignoring unsupported
declaration attribute ...` lines; redirect it only if needed. Under Wine the
serial build takes roughly four minutes, versus about nine seconds for a
native parallel build.

#### 4. Check the image and boot it

The output layout is identical to a POSIX-hosted `cfpkg` build: 760 object
files, `vmlinux` (~24 MB), `arch/x86/boot/compressed/vmlinux` (~4.2 MB),
`arch/x86/boot/setup.elf` / `setup.bin`, and `arch/x86/boot/bzImage` (~4.2 MB)
on the reference config. The all-CFabric setup payload still fits the
real-mode limit; the POSIX-hosted compiler gives `_end = 0x7f90` and the
Windows-hosted compiler gives `_end = 0x7fc0` (64 bytes of headroom below
`setup.ld`'s `0x8000` assert), differing only by 48 bytes of setup `.text`
between the two compiler host builds:

```sh
readelf -sW /tmp/opencode/linux-win/arch/x86/boot/setup.elf | grep ' _end$'
#   ... 00007fc0     0 NOTYPE  GLOBAL DEFAULT   15 _end
```

Boot the resulting ELF kernel under QEMU like any other build. Use a generous
watchdog (`timeout 50`): the reference config has no ACPI poweroff and can sit
through the 30-second video-mode prompt, so the watchdog exits with 124 after
the guest halts.

```sh
timeout 50 qemu-system-x86_64 \
    -kernel /tmp/opencode/linux-win/arch/x86/boot/bzImage \
    -initrd /tmp/opencode/initrd.cpio \
    -m 512 -nographic -serial file:/tmp/opencode/boot-win.log \
    -monitor none -no-reboot \
    -append "earlyprintk=serial,ttyS0 console=ttyS0 panic=-1 rdinit=/init"
grep -E "Linux version|Run /init|System halted" /tmp/opencode/boot-win.log
```

Expected lines include the CFabric banner
`Linux version 6.12.0 (cfabric@reproducible) (gcc (CFabric 1.6.0) 14.2.0) #1 Thu Jan  1 00:00:00 UTC 1970`,
`Run /init as init process`, and `reboot: Power off not available: System halted instead`.
The test initramfs marker can be swallowed by an initial-console warning, as
it is for the POSIX-hosted baseline; reaching `Run /init as init process` is
the boot success criterion.

#### 5. Validation and implementation notes

In the reference validation:

- 695 TUs compiled with 0 failures; the generated `timeconst.h` matched the
  kbuild baseline byte-for-byte.
- Two clean Windows-hosted builds produced byte-identical complete trees
  (87,510 files), including all 760 objects, `vmlinux` and `bzImage`.
- The resulting `bzImage` reached `Run /init as init process` and halted
  exactly like the Linux-hosted baseline.
- `make test-windows-host` passes under Wine: compiler/cfpkg smoke checks,
  Windows PE compilation and execution, x86-64/i386 Linux ELF object
  generation, `.S` preprocessing, self-hosted relink (`self-cfabric.exe`), and
  cfpkg's gzip tool. Set
  `CF_WIN_KERNEL_SRC=/path/to/configured/linux` (or the older
  `CF_WINE_KERNEL_SRC`) to add the full kernel build to that suite. CI runs
  `make test-windows-host` without the optional kernel tree; the full build
  needs an external kernel source tree and about four minutes under Wine.

Validated without Wine on WSL2 through native Windows interop (Debian WSL,
Windows 10 19045, `WSLInterop` binfmt handler):

- `make test-windows-host` passes using the WSL runner, including the
  `setjmp`/`longjmp` executable and the unused-static-inline asm prune check.
- A clean Windows-hosted `cfpkg.exe kernel linux build C:\work\linux-6.12`
  (invoked directly from WSL with `WSLENV=CF_WIN_MSVCRT CF_WIN_MSVCRT=1`)
  compiled 704 TUs with 0 failures and produced `vmlinux`, `setup.elf`,
  `setup.bin` and `bzImage`; `setup.elf` `_end` was `0x7fc0`.
- QEMU booted the resulting `bzImage` with the test initramfs through
  `Linux version 6.12.0 (cfabric@reproducible) (gcc (CFabric 1.6.0) 14.2.0)`,
  `Run /init as init process`, the `CFABRIC BOOT OK` marker and
  `System halted instead`.

What makes the Windows host work:

- `src/host_win32.c` provides anonymous `VirtualAlloc`/`VirtualProtect`
  mappings, `MoveFileExA` replacement `rename`, a `FindFirstFileA` directory
  shim, `realpath`/`getline`/environment/time shims, dynamic loading, JIT
  instruction-cache flushing, and single-process pthread/key/TLS fallbacks.
  `CF_HOSTED_POSIX` is enabled for `_WIN32`, and serial multi-TU links get the
  larger planned code slab in `runtime.c`.
- The virtual Windows headers and import classifier cover the host surface
  (UCRT/msvcrt stdio, kernel32 APIs) without a Windows SDK. `CreateFileA` and
  `CreateFileW` are classified as kernel32 imports (the real Windows loader
  rejects them from ucrtbase; Wine tolerated the misclassification). The PE64
  writer splits large `.data` images into sections whose `VirtualSize` spans
  zero-filled tails, keeping `cfabric.exe` around 21 MB / 43 sections instead
  of hundreds of megabytes for its static tables.
- `tools/cfpkg/util.c` runs child processes through `CreateProcessA` with
  standard Windows argument quoting and inherited stdio handles; Wine's
  `_spawnvp` did not preserve quoted `-DNAME="string"` arguments. It also
  uses `MoveFileExA` for replacement renames and fixes the first-entry
  `readdir` shim. Windows `_access()` rejects `X_OK`, so executable checks
  ignore the execute bit there, and sibling `cfabric.exe` lookup falls back to
  `GetModuleFileNameA` when the launcher passes only a basename in `argv[0]`.
- On Windows x64, CRT `setjmp` saves `rdx` as `_JUMP_BUFFER.Frame`, and
  `longjmp` treats a nonzero Frame as an SEH unwinding request. The x64
  backend zeroes `rdx` at `setjmp`/`_setjmp` call sites so `longjmp` uses the
  direct register-restore path, which does not require the PE unwind tables
  that CFabric images do not emit.
- `tools/cfpkg/kernel.c` passes explicit Linux targets for every main-kernel,
  vDSO, realmode, compressed and setup compile/preprocess/assemble step
  (`x86_64-linux` or `i386-linux`, with matching `--arch`), so the Windows
  host's default target cannot leak into preprocessing or object formats. It
  invokes `conmakehash.exe` on Windows and computes `timeconst.h` with
  `tc_muldiv` instead of 128-bit division (the Windows CRT has no
  `__udivti3`).
- Self-hosting exposed and fixed several compiler issues: `sizeof` of a
  dereferenced array of function pointers, C99/C11 not being misread as C23,
  `LLONG_MIN`/`LLONG_MAX`/`ULLONG_MAX` in virtual limits, Win64 sibling tail
  calls clamping stack arguments, 16-byte `jmp_buf` alignment, and defining
  `__linux__` for `x86_64-linux` targets compiled from Windows. Regression
  coverage for the function-pointer `sizeof` case lives in
  `tests/core/test_correctness_fixes.py`; the Windows-host suite is
  `tests/windows_host/test_windows_host.py`.

The pipeline limitations from `docs/linux-kernel-boot.md` still apply:
`CONFIG_SMP` is unsupported, non-empty `CONFIG_INITRAMFS_SOURCE` is rejected,
objtool/sorttable are skipped, and only x86-64 kernels are built. On the
Windows host side, this milestone covers the C frontend, x86/x86-64 Linux
kernel compilation and Windows x86/x86-64 PE/COFF output; other frontends and
`libcfabric` require the POSIX-hosted compiler.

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

- The self-hosted Windows `cfabric.exe`/`cfpkg.exe` toolchain is the C/x86
  subset of CFabric for a 64-bit Windows host. It keeps the C frontend,
  assembler, x86/x86-64 backends, ELF/COFF/PE image writers and internal
  linker; other language frontends, checked C/micro, the Wren VM, ARM64
  Windows image writers and `libcfabric` remain POSIX-host-only.
- Windows-hosted execution is serial: fork pools, pthread workers and
  fork-isolated `watch` mode are replaced by sequential child processes or
  in-process evaluation. `cfpkg kernel linux build -jN` accepts the option but
  runs one TU at a time.
- For Windows PE output, ARM64 images are validated structurally with
  `llvm-readobj` (there is no practical Windows ARM64 user-mode runner in this
  test environment). IA-32 images are executed under Wine when the installed
  Wine provides 32-bit/WoW64 support; otherwise those execution checks skip
  cleanly after the structural checks pass.
- Executables use a fixed image base (`0x140000000`) with ASLR disabled; DLLs
  emit base relocations and are relocatable.
- No `.pdata`/`.xdata` unwind records are emitted. Normal calls and returns
  work, but SEH and C++ exceptions are not supported. `setjmp`/`longjmp` use
  the CRT's aligned `jmp_buf` storage; x64 `setjmp` calls pass a zero SEH
  frame pointer so `longjmp` takes the non-unwinding restore path.
- `-c` materializes C99 constant global initializers directly in `.data`
  (scalar values and `ADDR64` relocations for pointers); the PE path also runs
  its initializer cores from the entry stub.
- The parallel loop runtime (`--parallel`) is not emitted for Windows yet.
- Win32 API headers (`<windows.h>`), COM, sockets and other Windows-specific
  FFI surfaces are out of scope for user programs. The Windows-hosted compiler
  itself uses hand-declared Win32 imports and virtual headers, not a Windows
  SDK.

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

`make test-windows-host` builds `cfabric.exe` and `cfpkg.exe` and runs
`tests/windows_host/test_windows_host.py` under `wine`/`wine64` (or `$CF_WINE`)
when available, otherwise natively through WSL interop (forwarding
`CF_WIN_MSVCRT` via `WSLENV`). It checks compiler/cfpkg startup, native
execution of generated PE images including `setjmp`/`longjmp`, x86-64/i386
Linux ELF object creation, `.S` preprocessing, unused static inline asm
pruning, self-hosted relinking of `self-cfabric.exe` and use of the
self-hosted binary, and the cfpkg gzip kernel tool. Set
`CF_WIN_KERNEL_SRC=/path/to/configured/linux` (or `CF_WINE_KERNEL_SRC`) to
run the full `cfpkg.exe kernel linux build` too (see the Windows-hosted
kernel guide above); CI runs the smoke/self-host suite without the optional
kernel tree.
