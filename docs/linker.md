# CFabric Universal Linker

CFabric can link relocatable objects itself instead of handing them to the
system linker:

```sh
cfabric --linker=cfabric --arch=i686 -o kernel.elf entry.o kernel.o libgcc.a
```

`--linker=system` keeps the previous behaviour for explicit object links and
invokes the host linker. Single-input hosted executable output (`-o` / `--exe`)
also uses CFabric's internal self-contained hosted writers by default on
supported targets; see [Hosted executable linking](#hosted-executable-linking)
below.

## Why

Object emission is already multi-target: CFabric writes ELF32 (IA-32),
ELF64 (ARM64, RV64, s390x), Mach-O, COFF and wasm objects. Linking was the part that
was outsourced per platform. The universal linker gives every target the same
static link path, so a cross build no longer needs a target `ld`.

## Architecture

Three layers, one core (`src/link/`):

| Layer | Files | Responsibility |
|---|---|---|
| Neutral model + driver | `link.h`, `link_core.c` | Symbol resolution, archive handling, `--gc-functions` reachability, section layout, relocation loop |
| Format I/O | `link_elf.c`, `link_image.c` | ELF32/ELF64 + `ar` reader; static ELF `ET_EXEC` writer |
| Target appliers | `link_targets.c` | Machine, ELF class, byte order, field size and relocation function |
| s390x startup and imports | `link_s390x.c`, `link_zos.c` | Linux startup and syscall helpers, z/OS side decks and ELF import tables |

The driver shares the reader, symbol resolution, layout and image writer across targets.

### Link model

- `CfLinkModule` - one input object: sections (index-preserving, so symbol and
  relocation section references stay valid), symbols and relocations.
- `CfLinkTarget` - `{ name, machine, is64, big_endian, apply, field_size }`.
- Layout: an RX segment (executable and read-only alloc sections) followed by
  an RW segment (writable `PROGBITS`, then `NOBITS`, then `COMMON` symbols).
  Standalone images with z/OS imports add a read-only segment for the loader tables.
- Symbol ranking: strong definition > weak definition > common; duplicate
  strong definitions are an error.
- Archive members are pulled **lazily**: a member is linked only when it defines
  a symbol that is referenced but not yet defined (the standard `ld` rule). This
  is what lets `libgcc.a` be passed whole without duplicate helpers.

### Linker-defined symbols and GC roots

Two options stand in for the common parts of a linker script:

```sh
cfabric --linker=cfabric --arch=i686 --gc-sections \
  --defsym=__kernel_start=.text --defsym=__bss_start=.bss \
  --defsym=__bss_end=.end --defsym=__kernel_end=.end \
  --keep-section=.multiboot \
  -o kernel.elf entry.o kernel.o libgcc.a
```

- `--defsym=NAME=VALUE` defines a symbol. `VALUE` is a number or a layout
  keyword: `.text` (RX base), `.data` (RW base), `.bss` (first bss byte) or
  `.end` (end of image).
- `--keep-section=NAME` seeds `--gc-sections` reachability with every section
  whose name starts with `NAME` (e.g. a Multiboot header, which nothing
  references through a relocation).

`-T script.ld` is accepted but the script itself is not parsed; pass the bases
and symbols you need explicitly (as above). `--gc-sections`, `-nostdlib` and
`--no-warn-rwx-segments` are understood.

### Drop-in for a kernel link

A wrapper turns an `ld` line into a CFabric line:

```sh
#!/bin/sh
exec cfabric --linker=cfabric --arch=i686 --gc-sections \
  --defsym=__kernel_start=.text --defsym=__bss_start=.bss \
  --defsym=__bss_end=.end --defsym=__kernel_end=.end "$@"
```

With `LD=/path/to/wrapper` and `CC=cfabric --arch=i686`, BeOS Lite's existing
link line (`$(LD) -T linker.ld -nostdlib --no-warn-rwx-segments --gc-sections
-o kernel.elf ... libgcc.a`) links entirely through CFabric.

## Supported targets and relocations

| Target | ELF machine | Implemented relocations |
|---|---|---|
| IA-32 | `EM_386` (3) | `R_386_32`, `R_386_PC32`, `R_386_PLT32`, `R_386_16`, `R_386_8` |
| AArch64 | `EM_AARCH64` (183) | `ABS64/32/16`, `PREL64/32`, `ADR_PREL_PG_HI21`, `ADD_ABS_LO12_NC`, `LDST{8,16,32,64}_ABS_LO12_NC`, `JUMP26`, `CALL26` |
| RISC-V 64 | `EM_RISCV` (243) | `32`, `64`, `BRANCH`, `JAL`, `CALL`, `CALL_PLT`, `PCREL_HI20`, `HI20`, `LO12_I`, `LO12_S`, `ALIGN`, `RELAX` |
| s390x | `EM_S390` (22) | `R_390_8/16/32/64`, `PC16/32/64`, `PLT32/64`, `PC16DBL/32DBL`, `PLT16DBL/32DBL`, `GLOB_DAT`, `JMP_SLOT`, `RELATIVE` |

Unsupported relocation types are reported as errors with the object, target
and type, never patched silently. `R_RISCV_PCREL_LO12_*` needs the paired
`HI20` relocation to resolve and is not implemented yet.

## Experimental inline syscalls

Pass `--syscalls` when compiling source for Linux (x86-64, AArch64, RV64,
s390x) or macOS (arm64, x86-64). CFabric emits the target's syscall instruction at eligible direct
calls, so the static linker can omit the corresponding libc wrappers. The
flag is off by default. It leaves existing object files and other targets
unchanged. Hosted `--exe` builds still use their usual startup code and may
still need libc.

The current list covers the following functions with their usual prototypes.

* File operations include `read`, `write`, `pread`, `pwrite`, `close`, `dup`,
  `lseek`, `fsync` and `ftruncate`.
* Process and user IDs include `getpid`, `getppid`, `getuid`, `geteuid`,
  `getgid` and `getegid`.
* `_exit` and `_Exit` use Linux `exit_group` or macOS `SYS_exit`. Ordinary
  `exit` keeps its existing handling so libc can run cleanup handlers.

On macOS, `cfabric --syscalls --exe hello.c -o hello` uses BSD syscalls
for these functions. Mach traps and iOS targets are unchanged. The flag
does not remove the dependency on libSystem. Apple [does not guarantee
kernel syscall compatibility](https://developer.apple.com/library/archive/qa/qa1118/_index.html)
across OS releases.

**Limitations.** Inlined file operations return `-1` on error without setting
`errno`. They bypass libc thread cancellation and symbol interposition,
including replacements supplied by another object at link time. Leave the
flag off if your program relies on those behaviors. Indirect calls, weak or
renamed declarations, incompatible prototypes and functions defined in the
same translation unit keep their normal handling.

For example, this AArch64 Linux program supplies its own entry point and
needs no libc or dynamic loader.

```c
/* hello.c */
#include <unistd.h>

void _start(void) {
    _exit(write(1, "hello\n", 6) == 6 ? 0 : 1);
}
```

```sh
cfabric --target=aarch64-linux --syscalls -c hello.c -o hello.o
cfabric --target=aarch64-linux --linker=cfabric -o hello hello.o
chmod +x hello
```

## Omitting free in short-lived programs

`--no-free` (also `--nofree`) omits direct calls to the external libc
`free` function in compiled source. Arguments still run, so `free(f())`
still calls `f()`. Indirect calls, functions defined in the same translation
unit, weak or renamed symbols and calls inside prebuilt libraries are
unchanged. The flag leaves `realloc`, file closing and thread joins intact.

Use this only for short-lived programs with a bounded allocation budget.
The allocator cannot reuse the retained blocks, so memory consumption can
grow with cumulative allocation until the process exits. Avoid this flag
for libraries, long-running processes or programs that replace libc
`free` at link time. It is off by default and independent of `--syscalls`.

## s390x linking

```sh
cfabric --arch=s390x --link main.c helpers.c -o linux.elf
cfabric --zos --link main.c helpers.c -o zos.elf
```

Both modes accept big-endian ELF64 objects and archives and default to
a text base of `0x01000000`. Linux uses `_start` and supplies one that calls
`main` when needed. Use `-nostdlib` for your own startup and system calls.
Experimental z/OS images enter through the object's `main` wrapper and
use `ELFOSABI_STANDALONE`. `--entry=NAME` overrides the default in either
mode. See [s390x](s390x-target.md) for the simulator, side-deck inputs
and the limits of this ELF model on native z/OS.

## What is not covered yet

- Shared objects / dynamic linking (`.so`, `.dylib`, `.dll`) - keep using the
  system linker for `-shared` / `-fPIC`.
- GOT/PLT synthesis and TLS relocations. (This applies to the
  `--linker=cfabric` static linker; the self-contained ELF writers used by
  `--exe`, `--link` and `-shared` have their own GOT and initial-exec,
  general-dynamic (GOT `tls_index` + `__tls_get_addr`) and compiler-object
  TLSDESC TLS support. Hosted ELF32 ARMv7/RV32/i386 executables use
  initial-exec TLS and shared libraries use general-dynamic TLS with
  8-byte GOT pairs. RV32 is structurally tested only.
  CFabric `-mtls-dialect=desc` codegen is supported
  for x86-64, AArch64 and RV64 ELF targets. Remaining TLS limits: x86-64
  Mach-O dylib TLS, ARM64 PE DLL TLS, and cross-module/extern TLS imports
  are not implemented, and OpenBSD rejects TLSDESC objects.)
- Mach-O, COFF and wasm object *inputs* (their object *output* already exists).
- Full linker-script parsing: simple scripts are reproduced with `--defsym`,
  `--keep-section` and explicit bases.

## Hosted executable linking

This is separate from the static ELF `src/link/` linker above. For a hosted
single-input executable on macOS arm64/x64 or Linux arm64/x64, CFabric can emit
and link the final Mach-O or ELF image itself without spawning `cc`, `ld`,
`clang` or `codesign`:

| Host target | Internal path |
| :--- | :--- |
| macOS arm64 | In-memory Mach-O object capture and merge (`cf_arm64_capture_object` / `cf_arm64_link_objects`), then direct MH_EXECUTE writing and ad-hoc signing |
| Linux arm64 | Same arm64 object model feeding the self-contained ELF64 writer |
| macOS x64 | In-memory image-snapshot capture, cross-object fixup binding and merge (`cf_x64_capture_object` / `cf_x64_link_objects`), or single-TU fusion of C-generating frontends with their CORE C unit |
| Linux x64 | Same x64 image snapshots/fusion feeding the self-contained ELF64 writer |

The path covers Wren-native, C programs with CORE runtimes, TypeScript
programs and their selected CORE runtime sources, and eligible single-object
frontends (Fab, Typed Forth, Lisp, Swift, legacy Micro frontends, C). A CORE
runtime unit compiled for an in-process link is source-selected to the helpers
the program references and their transitive dependencies, keeping small AOT
binaries compact without relying on a system `--dead_strip`. On x86-64,
Wren-native and C programs with a CORE unit keep the direct image-fixup mode and
fuse the selected CORE C source into the program translation unit before writing
the executable; TypeScript CORE links and all arm64 links capture program and
CORE objects/snapshots separately and merge them in memory. The x86-64
snapshot merge stores its fixup list in a growable heap table (recording,
GOT-extern entries and cross-object merge), so large batched outputs such as
the TypeScript native-batch fixture link without a fixed fixup limit.
Self-contained
Linux ELF images declare `DT_NEEDED` for `libc.so.6` and add `libm.so.6` when
any imported symbol is a math entry point (`trunc`, `floor`, `ceil`, `sin`,
`pow`, ...); this is required by the Wren-native runtime and C programs calling
math functions on glibc. macOS images resolve math through libSystem. The BSD
ELF writers keep their platform libc soname and do not add a libm dependency.

Fallback to the external `cc` path remains intentional for `--linker=system`,
explicit `--link` object merges routed to the system linker, shared libraries,
package libraries or custom linker roots, parallel runtime mode, Vala/V link
artifacts, Windows and unsupported cross targets. Debug builds (`-g`) are
carried through the arm64 object-merge and x86-64 snapshot paths, which forward
the prebuilt DWARF into the final image; the x86-64 fused CORE translation-unit
path does not emit DWARF. `--linker=cfabric` selects the internal hosted writer
wherever supported. Tests live in `tests/linker/test_hosted_internal.py` (with
`PATH=/nonexistent` to prove no external tools are spawned), alongside
`test_macho_selfcontained.py` and `test_elf_selfcontained.py`.

## Testing

`tests/linker/test_linker.py` compiles IA-32 TUs, links them with
`cfabric --linker=cfabric` (plain objects and an `ar` archive), boots the
image under QEMU and checks the exit code. It also checks that an unresolved
symbol is diagnosed instead of being zero-filled.

`tests/test_s390x_link.py` covers linked s390x programs, including
cross-object calls, data relocations, archive lookup, explicit entry points,
the experimental z/OS wrapper and simulated DLL imports.
