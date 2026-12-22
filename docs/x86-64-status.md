# Linux x86-64 status

The x86-64 backend (SysV AMD64) is the host backend on Linux x86-64: the
in-process JIT executes its output natively. This page records what works,
what does not, and where the remaining gaps live. Hosted AOT output is now
available natively on this host (see below).

## Working

- **JIT execution** of every program in the differential suite
  (`tests/differential/run_tests.py`, 43/43 + 2 pre-existing skips).
- **Hosted ELF output** through the generic object writer
  (`src/arch/object.c`): `-c` objects, `--exe` executables, multi-TU
  `--jobs` linking, `-shared`/`-fPIC` shared libraries and `-pie`. Function
  interposition through the PLT works; data interposition (copy
  relocations) does not.
- **Object-IR batching**: large hosted object compiles process IR one
  function batch at a time when `CF_OBJECT_JOBS` is set, keeping only that
  batch's nodes live so a translation unit can exceed `MAX_NODES`. x86-64
  batches serially in one process; ARM64 also forks workers. Covered by
  `test_pipelined_object` in `tests/integration/test_tooling.py`.
- **Static data caveat**: a hosted executable that combines a large static
  data object with a function-pointer initializer currently references the
  pointer at the wrong offset (observed: `fn` stored at `0x4010` but loaded
  at `buffer + 1000`). Tracked as a separate object-layout bug.
- **TLS**: `_Thread_local` and GNU `__thread`, including block-scope static
  thread-local declarations, are isolated per thread in the JIT (each thread
  gets a private block on first access; externs such as `errno` come from
  `dlsym`), in hosted ELF objects (`.tdata`/`.tbss` sections; non-PIC objects
  use initial-exec `@gottpoff` relocations, `-fPIC` objects use
  general-dynamic `R_X86_64_TLSGD` plus `__tls_get_addr`), and in
  self-contained Linux/BSD ELF executables, multi-TU/object links and shared
  libraries. Executables use initial-exec `R_X86_64_TPOFF64`; shared
  libraries use general-dynamic 16-byte GOT `tls_index` pairs with
  `R_X86_64_DTPMOD64`/`R_X86_64_DTPOFF64` so they can be `dlopen`ed without
  startup preload. Compiler-generated TLSDESC objects (Clang
  `-mtls-dialect=gnu2`, including `_TLS_MODULE_BASE_` + DTPOFF32 local-static
  sequences) are also linked through GOT descriptor pairs and
  `R_X86_64_TLSDESC` relocations. OpenBSD executables instead resolve their
  TLS GOT slots to static TP-relative offsets because OpenBSD's `ld.so`
  rejects dynamic TLS relocations; OpenBSD shared TLS objects are emitted and
  structurally tested but not runtime-preloaded, and TLSDESC objects are
  rejected there. Covered by `test_x64_tls`/`test_x64_object_tls`
  in `tests/integration/test_tooling.py`, the ELF structural suites, and the
  Linux/BSD QEMU runtime suites (pthread isolation, cross-TU executable and
  shared library, `dlopen`).
- **`alloca` / `__builtin_alloca`**: dynamic stack allocation with calls
  afterwards; register staging is `rbp`-relative, so a lowered `rsp` cannot
  corrupt it. Covered by `tests/programs/44_alloca.c`.
- **Variadic function definitions**: `va_start`/`va_arg`/`va_copy`/`va_end`
  on the SysV `__va_list_tag` record (24 bytes), with a 176-byte
  argument-register save area in the prologue. Covered by
  `tests/programs/43_varargs.c`.
- **Atomics**: `__atomic_*` / C11 atomics on 1/2/4/8-byte integer and pointer
  objects, including fetch-add, fetch-and/or/xor, exchange, compare-exchange
  (success and failure) and thread fences, lowered to `lock xadd`,
  `lock cmpxchg`, `xchg` and `mfence/lfence/sfence`. Covered by
  `tests/programs/42_atomics.c`.
- **`long double` (x87 80-bit, 16-byte object)**: `long double` is the
  native x87 extended type (`LDBL_MANT_DIG == 64`), with x87
  arithmetic, comparisons, conversions and `isnan`/`isinf`/`isfinite`/
  `signbit`. The SysV memory-class ABI is implemented: arguments travel in
  the stack argument area (16-byte aligned), results return in `st(0)`, and
  variadic definitions read it from `overflow_arg_area`. Covered by
  `tests/programs/45_long_double.c` and the native interop test in
  `tests/integration/test_tooling.py`.
- **x86-64 Mach-O TLS**: self-contained executables emit TLV descriptors/templates, `MH_HAS_TLV_DESCRIPTORS`, per-thread export trie entries, `__tlv_bootstrap` binds and TLVP fixups (Rosetta-tested); dylib TLS remains unsupported.
- **Windows x64 cross-target** (PE32+/COFF): executables now emit `.tls` and a PE32+ TLS directory and access TLS through `GS:[0x58]`; IA-32 PE32 uses `FS:[0x2C]` and ARM64 PE32+ uses the TEB `x18` pointer with matching TLS directories. Windows x64/IA-32 DLLs use the loader-written `_tls_index` and support base relocation of TLS metadata; x64/IA-32 DLL TLS is Wine-tested. ARM64 PE DLL TLS and cross-module/extern TLS imports remain unsupported.
- **Compile speed**: 0.55 ms pipeline geomean over 46 programs, 2.3x faster
  than TinyCC and 31x faster than GCC `-O2` on this host (see
  `docs/performance.md`).

## Gaps

Each of these is a substantial cross-cutting feature, not a local fix.

| Gap | Where | Why it is large |
| :--- | :--- | :--- |
| Parallel object workers (x86-64) | `src/arch/bitstream_arm64_parallel.inc` | x86-64 object-IR batching runs serially in one process (`CF_OBJECT_JOBS`); the forked worker pipeline is still ARM64-only. Separately, a single function larger than the 16-bit wire space (`MAX_NODES`) cannot be emitted even with batching. |

## Runtime performance

Native x86-64 results (AMD Ryzen 9 7950X3D) are in `docs/performance.md`:
2.28x faster than TinyCC and 94.4% of Clang `-O3` on the benchmark set. The
largest remaining runtime gaps are World3 (1.87x slower than `-O3`), Bytecode
VM (1.63x), Core War (1.44x) and 3-Body Orbit (1.34x). The 3-Body kernel used
to emit 5x Clang's code; a tighter x64 inlining rule (medium multi-site leaves
are no longer inlined into hot loops) roughly halved it.

A second host (WSL2, Intel i5-7400) measured 1.189x vs Clang `-O3` on
`origin/main` and 1.124x with the x86-64 codegen commit (89.0% of `-O3`
speed); the examples matrix measures 1.25x geomean there. The x64 backend
selects VEX-128 forms, BMI2 shifts and `lzcnt`/`tzcnt` when the JIT host
supports them (hosted object output stays on the baseline unless
`CF_X64_CPU=v3`), emits dense-switch jump tables and strength-reduces
power-of-two division/modulo. `CF_X64_NO_AVX=1` and `CF_X64_NO_BMI2=1` force
the baseline for A/B measurement.
