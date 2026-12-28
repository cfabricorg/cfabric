# Changelog

All notable changes to CFabric are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project uses
[Semantic Versioning](https://semver.org/).

## [1.2.0] - 2026-12-06

### Added
- **24 Micro-Language Frontends (`src/micro/`)**: Added **Odin** (`.odin` / `--lang odin`), **D** (`.d` / `--lang d`), **Ada** (`.adb`, `.ads` / `--lang ada`), and **Mojo** (`.mojo` / `--lang mojo`), bringing the experimental micro-language family to 24 frontends.
- **Verilog-2001 FPGA HLS & Synthesis Verification**:
  - `src/fpga/verilog.c`: Split basic blocks on `OP_MEM_LD`/`OP_MEM_ST` for multi-cycle memory ordering, handled `OP_STR_ADDR` and `OP_EXTERN_CALL`, and connected testbench memory + `data_arena` preloading.
  - Verified **55/55** micro-conformance kernels (`tests/micro/test_micro_conformance.py`) across native execution and Verilator simulation, **6/6** FPGA HLS kernels (`tests/backends/fpga/test_fpga_hls.py`), and **4/4** Yosys synthesis checks (`tests/backends/fpga/test_fpga_synth.py`).
- **IR & Optimization Correctness Suites**: Added `tests/core/test_ir_invariants.py` and `tests/core/test_opt_correctness.py` (A/B `-O0` vs `-O2` verification across 11 optimization categories).
- **Reproducible Benchmark Harness (`benchmarks/run_benchmarks.py`)**: Added per-phase compiler timing (`parse`, `ir_gen`, `opt`, `codegen`) and `benchmarks/results.json`.
- **Release Readiness Report (`docs/M10_RELEASE_READINESS.md`)**: Published final architecture overview, supported language matrix, compiler target matrix, conformance results, FPGA validation results, and known limitations.

### Fixed
- **`src/frontend/c_synth.c` (`OP_MUX` ARM64 miscompilation)**: Disabled `can_mux_branch` on ARM64 (matching `ARCH_RV64` and `ARCH_XTENSA`), fixing `while` + `else if` + `break` (`binary_search`) miscompilation at both `-O0` and `-O2`.

## [Unreleased]

### Added

- **OpenQASM 2 frontend and quantum statevector runtime:**
  `src/frontend/qasm/qasm.c` (`.qasm` / `--lang=qasm`) lowers circuits to the
  `CF_RT_GROUP_Q` CORE capability in `src/runtime/q/q_core.c` (≤24 qubits,
  sparse 2q/3q gate loops, single-pass `cfrt_q_u3`, `cfrt_q_re`/`cfrt_q_im`).
  Supports `qreg`/`creg`, `measure`, `reset`, `barrier`, `if (creg == N)`,
  user-defined `gate` definitions with parameter substitution, `sin`, `cos`,
  `tan`, `exp`, `ln`, `sqrt` and `^` parameter expressions, `--qasm-shots=N`
  histograms and `--qasm-seed=N`, and rejects aliased qubits. Examples in
  `examples/qasm/`,
  guide in `docs/qasm.md`; 10 statevectors verified against itsubaki/qasm in
  `tests/frontends/qasm/oracle_golden.json`, with `make test-qasm` and
  optional `make test-qasm-oracle QASM_ORACLE=...`. OpenQASM 3 declarations
  (`qubit[n]`, `bit`, `bit m = measure q`, `c = measure q`, register
  broadcast, `reset q`), plus hybrid C examples `examples/q/chsh.c` and
  `examples/q/qaoa.c` using `cfrt_q_*` from a classical host loop.
  OpenQASM 3 gate modifiers `ctrl`/`negctrl`/`ctrl(n)` (chained and
  broadcast), `gphase`, the `U` primitive phase convention, `def` subroutines
  with qubit/register parameters, `const`, classical boolean `if` blocks and
  gate definitions shadowing built-ins; runtime gains `cfrt_q_cgate` and
  `cfrt_q_phase_mask`. `for int i in [a:b]` loops (compile-time unrolled) and
  compile-time `int`/`float` variables with `**`, shifts, `int()`, `float()`
  and `sqrt` unlock the remaining upstream files: all 22 itsubaki
  `testdata`/`svg` circuit files run and 11 are statevector-verified against
  itsubaki/qasm. `examples/qasm/error_correct.qasm` runs the 3-qubit bit-flip
  code. Runtime gains `cfrt_q_sample` (joint masked sampling) and stochastic
  trajectory channels `cfrt_q_bitflip`, `cfrt_q_phaseflip` and
  `cfrt_q_depolarize`; `examples/q/bitflip_code.c` demonstrates the repetition
  code under bit-flip noise. New `CF_RT_GROUP_QDM` density-matrix runtime
  (`src/runtime/q/qdm_core.c`, ≤10 qubits) with `cfrt_dm_alloc/free`,
  `cfrt_dm_gate1/u3/gate2`, exact `cfrt_dm_bitflip/phaseflip/depolarize`,
  `cfrt_dm_prob`, `cfrt_dm_prob_index` and `cfrt_dm_purity`;
  `examples/q/bitflip_code_dm.c` matches the exact repetition-code error
  probabilities and purity. New `CF_RT_GROUP_STAB` Clifford stabilizer runtime
  (`src/runtime/q/stab_core.c`, ≤64 qubits): `cfrt_st_alloc/free/seed`,
  `cfrt_st_gate1` (H X Y Z S SDG), `cfrt_st_gate2` (CX CZ SWAP CY),
  `cfrt_st_measure` (Z/X/Y basis) and `cfrt_st_prob`;
  `examples/q/ghz_stabilizer.c` builds and measures a 32-qubit GHZ state.
  `.qasm` gains `--qasm-backend=state|stab|dm`, `--qasm-noise=P` and
  `--qasm-noise-model=depolarizing|bitflip|phaseflip` (noise after every
  primitive gate on the touched qubits), plus recursive `include` file
  resolution relative to the including file/cwd with cycle/depth checks.
  Stabilizer support grows to multi-word 1024-qubit tableaux with
  `cfrt_st_clone`, `cfrt_st_reset`, `cfrt_st_sample` (0..62 bits without
  collapse) and `cfrt_st_expect` (Pauli expectation on 0..63). Density matrix
  gains `cfrt_dm_seed`, `cfrt_dm_measure`, `cfrt_dm_cgate`,
  `cfrt_dm_phase_mask`, `cfrt_dm_gate3` (CCX/CSWAP), `cfrt_dm_reset`,
  `cfrt_dm_amplitude_damp`, `cfrt_dm_re/im` and `cfrt_dm_linear_entropy`.
  Statevector `cfrt_q_cgate`/`cfrt_q_phase_mask` iterate the sparse subspace
  for 1-2 controls; the frontend peephole cancels/merges same-qubit 1q gates.
  Adds `make test-qasm-itsubaki`. `--qasm-backend=auto` probes the stabilizer
  backend first and falls back to the statevector for non-Clifford circuits
  (≤24 qubits; noise or `CF_QASM_STATE` forces statevector). The classical
  layer gains runtime `int`/`float`/`bool` variables with assignments
  (`= += -= *= /= %=`), `while` loops, variables in gate parameters and
  conditions, block declarations, `def` classical (`int`/`float`) parameters
  and `return;`.
- **`cfpkg kernel` internal tools (no GNU awk/objcopy/`ld -r`/hostprogs):**
  `objcopy-strip` ELF rewriter (vdso64.so and inner vmlinux.bin strips),
  `ld-r` partial linker for composite objects, C reimplementations of
  `gen-insn-attr-x86.awk` (inat-tables), `gen_crc32table`, `mkcapflags.sh`
  and `mkcpustr`, bounds/asm-offsets generation via a cfabric-compiled
  probe object, `cfabric -E/--preprocess-only` (with `-U` support and
  `__ASSEMBLER__` for assembly inputs) now drives all four `.lds.S`
  preprocessing steps, and the `relocs` hostprog (realmode and 64-bit
  vmlinux modes) is reimplemented internally. Verified end-to-end on a
  Linux 6.12 x86_64 allnoconfig tree: the resulting bzImage boots to
  `/init` under QEMU. Remaining externals are GNU ld for
  linker-script/shared links and gcc for `.S` assembly and the
  compressed/setup C objects.
- **cfabric fixes:** `alignof` on incomplete-bound arrays (element
  alignment, e.g. `crypto_tfm.__crt_ctx[]`), imm32 truncation for
  `mov $~imm32, %r32` (ibt.h endbr patch) and `repe`/`repz`/`repne`/
  `repnz` prefixes in the inline assembler, honouring
  `__attribute__((noinline))` during synth inlining, and PnR spill-slot
  compaction by liveness intervals (large-function frames shrink
  ~3×; a clean-built Linux kernel now boots on 16 KiB stacks).
  `make test-selfhost` now passes fully (243/243 TUs compile and the
  linked self-hosted compiler builds and runs the smoke program):
  `#include` splicing inside macro arguments, `__uint128_t` types,
  float↔`__int128` conversion, a recursive synth-inline guard, stale
  per-core flag leakage across TUs, host macros for `lib_mode`
  compiles, a larger data arena, and JIT-link fixes (per-function
  batching with object-style init-core chunking, unbatched GC
  discovery, libgcc runtime-symbol fallback, larger link tables).
- **Windows PE images get a real command line:** the entry stub now
  tokenizes `GetCommandLineA` (quote-aware) into `.data` buffers and
  calls `main(argc, argv)` with correct stack alignment, instead of
  `main(0, NULL)`; `process.h`/`io.h`/`dirent.h`/`fnmatch.h`/`glob.h`
  virtual headers and `strtok_s`/`_putenv_s`/`_fdopen`/`_fileno`
  declarations were added to the Windows target, and the
  `CF_WIN_MSVCRT=1` import mapping now covers the full stdio family.
  `cfpkg.exe` built entirely with CFabric
  (`--target=x86_64-windows --link`) runs its kernel tools under Wine
  with byte-identical outputs (inat-tables, crc32table, capflags,
  cpustr, objcopy-strip, ld-r, relocs, gzip); Windows fork pools in
  cfpkg degrade to sequential spawn execution. A Windows-hosted full
  kernel build still needs a `cfabric.exe` host port.


- **V frontend: the Vinix kernel compiles to an object file.** x86-64
  `asm volatile amd64 { … }` blocks (register/memory/flags operands,
  `rip`-relative operands, numeric and named labels), freestanding C
  header bridges (textual `#define`/enum constant fallback when host
  probes cannot compile kernel headers, hosted-preamble skipping for
  shadowed headers, extern declarations for V-only `fn C.` functions),
  by-value C struct eightbyte expansion for foreign parameters and
  exports, and whole-program fixes for large multi-module inputs
  (array descriptors, mutable arguments, address-of paths, or-block
  discards). See "Compiling Vinix" in
  [src/frontend/v/ROADMAP.md](src/frontend/v/ROADMAP.md#compiling-vinix).
- **Sega Saturn target (`--arch=saturn`)**: a new Hitachi **SH-2 (SH7604)**
  backend (`src/arch/bitstream_sh2.c`, `sh2_enc.c`) emitting 16-bit
  big-endian SuperH code with delay-slot branches, hardware multiply and
  restoring shift/subtract division helpers. `src/arch/bm_sh2.c` writes a Saturn CD image
  (`.iso`) or a boot ROM cartridge (`.ss`) with the Saturn system ID, IP
  header and AIP startup stub,
  or a plain SH ELF for QEMU. `examples/mandelbrot_saturn.c` renders the
  Mandelbrot set into a VDP2 NBG0 256-colour bitmap. `make test-saturn`
  checks the boot image and `make test-sh2-qemu` runs the differential probe
  under `qemu-sh4eb`. The target is experimental: it has not yet been shown
  to boot through a real Saturn BIOS, either on hardware or in a full Saturn
  emulator. See [docs/saturn-target.md](docs/saturn-target.md).

### Changed

- C and V can [sum consecutive loop indices](docs/performance.md#88-integer-range-sums-in-c-and-v)
  or add an unchanged integer in constant time on ARM64, x64 and RV64.
  V can reuse an unchanged map lookup for the whole range.

- TypeScript loops read numeric fields faster across different object layouts
  and when a local string selects the property. See
  [dynamic property read timings](docs/typescript-codegen.md#dynamic-property-reads).

- TypeScript loops that repeatedly add an unchanged numeric field or local
  can now run in constant time on ARM64 and x64 when every addition is exact.
  See [measurements and guard conditions](docs/typescript-codegen.md#exact-sums-of-invariant-fields).

- **TypeScript code generation**: Small numeric class instances and object
  literals can stay in registers when a loop only reads their fields or calls
  simple arithmetic methods. Direct calls to functions returning a property
  as `any` can now use the caller's unboxed numeric path. See
  [measurements and limitations](docs/typescript-codegen.md#scalar-replacement-and-field-reads).

- **TypeScript objects**: numbers are stored in the property itself, the first
  four properties inside the object, and property accesses compare one shape
  number instead of looking up the key. Reading and updating numeric properties
  in loops is several times faster. Returning a numeric property as `any` is
  slower, since it now has to make a box. See `docs/typescript-codegen.md`.

### Added

- **Sega Genesis / Mega Drive target (`--arch=genesis`)**:
  - Added a Genesis cartridge ROM writer in `src/arch/bm_68k.c` on the existing 68000 backend: 68000 vector table, SEGA header with checksum, an exception spin handler, and a startup stub that copies the image from the read-only cartridge into 64 KB of work RAM (`0xFF0000`), clears the data arena and continues from RAM. ROMs are padded to 1 MiB.
  - Added `examples/mandelbrot_genesis.c`, a 256x224 Mandelbrot drawn as VDP tiles + plane A tilemap in Q4.12 fixed point, and `examples/genesis_hello.c` as a colour-bar bring-up ROM, with `make genesis-mandelbrot`. See `docs/genesis-target.md`.
  - Extended the host 68000 runner (`tests/backends/68k/m68k_run.c`) with a Genesis boot mode and a minimal VDP model, and added `tests/test_genesis.py`: cartridge structure, executed-ROM VDP rendering (colour bars, Mandelbrot interior/palette), globals in RAM, and diagnostics.

- **Nintendo 64 target (`--arch=n64`)**:
  - Added a big-endian MIPS III flavour of the MIPS32 backend for the R4300i (MIPS-I lowerings for `mul`/`clz`, FPU and atomics kept) and a cartridge ROM writer in `src/arch/bm_mips32.c`: a supplied IPL3 image followed by a 256-byte aligned ELF32 loaded at `0x80000400`.
  - `--n64-ipl3=<file>` embeds the bootcode; `make n64-ipl3` fetches libdragon's open-source IPL3 into `build/n64` (nothing third-party is committed).
  - Added `examples/mandelbrot_n64.c`, a 320x240 RGBA5551 Mandelbrot in Q4.12 fixed point drawn through the uncached framebuffer alias and scanned out by the VI, with `make n64-mandelbrot`. See `docs/n64-target.md`.
  - Added `tests/test_n64.py` covering the cartridge layout, the MIPS III instruction subset, and the missing-IPL3 / object-output diagnostics.

- **PlayStation 1 target (`--arch=ps1`)**:
  - Added a little-endian MIPS I flavour of the MIPS32 backend for the PS1's R3000A: byte-order-aware instruction emission and fixups, `mul`→`mult`/`mflo` and `clz`→shift-loop lowerings, and diagnostics for what the R3000A lacks (no COP1 floating point, no `ll`/`sc` atomics).
  - Added a PS-X EXE writer (`src/arch/bm_mips32.c`) loaded at `0x80010000` with a `0x801FFFF0` stack, a DEV8/EXP2 setup for PCSX-Redux's debug output port, and a `putchar` that writes to it.
  - Added `examples/mandelbrot_ps1.c`, a 320x240 15-bit GPU Mandelbrot in Q4.12 fixed point uploaded scanline by scanline via GP0 `A0h`, with `make ps1-mandelbrot` / `ps1-mandelbrot-run`. See `docs/ps1-target.md`.
  - Added `tests/test_ps1.py`, the `mipsel` coverage-matrix entry (run under `qemu-system-mipsel -M malta`), and `--target=mipsel-bare` as the little-endian test flavour.

- **65816 target and the SNES, Atari 800 and NES Mandelbrot examples**:
  - Added `--arch=65816`/`--arch=snes`, a WDC 65C816 native-mode emitter (`src/arch/bitstream_65816.c`, `src/arch/w65816_enc.c`) built on the existing direct-page/software-stack design but with 16-bit A/X/Y, and `src/arch/bm_65816.c` for LoROM `.sfc` cartridges (internal header, vectors, checksum) or raw images. See `docs/65816-target.md`.
  - The 6502 backend now writes Atari 800 `.xex` executables (DOS 2.0S segments, `$80`-based zero page, CIO `putchar`) and NES `.nes` iNES cartridges (32K PRG at `$8000`, CHR-RAM, interrupt vectors). See `docs/6502-targets.md`.
  - Added `examples/mandelbrot_6502_atari800.c`, `examples/mandelbrot_6502_nes.c` and `examples/mandelbrot_65816_snes.c` with `make atari-mandelbrot`, `nes-mandelbrot` and `snes-mandelbrot`.
  - Added `tests/backends/65816/w65816_run.c` (65816 interpreter with SNES PPU-port capture), `test_65816_emu.py`, `test_65816_snes.py`, `test_6502_atari.py` and `test_6502_nes.py`.
- **c-testsuite conformance**: CFabric now passes all 220/220
  [c-testsuite](https://github.com/c-testsuite/c-testsuite) `single-exec` tests.
  Added `make test-c-testsuite` (clones into `build/c-testsuite`) and
  [`docs/c-testsuite.md`](docs/c-testsuite.md) with the list of compiler fixes
  the suite drove and manual-run instructions.

- **Fujitsu compiler-test-suite**: added
  `make test-compiler-test-suite` and
  [`docs/compiler-test-suite.md`](docs/compiler-test-suite.md). The C subset
  drove fixes for static loop induction variables, mixed-type SIMD copies,
  unsigned SIMD bounds, K&R functions and old-style prototypes, local mixed
  declarators, `auto`, aligned struct typedefs, `_Float16`/`__fp16`, virtual
  header gaps, and preprocessor compatibility. The runner skips OpenMP,
  `_Complex` and compile-only sources by default and currently passes
  20,371/21,167 selected tests.

- **C99 `_Complex` support**: `_Complex float`, `double` and `long double`
  objects (represented as two-field records, so storage, arrays, struct fields
  and the internal aggregate calling convention apply unchanged), imaginary
  literals (`1.0i`, `1.0fi`, `iF`/`Li` suffix orders), the usual arithmetic
  conversions and `+ - * /`, `==`/`!=`, unary `-`, `!` and GNU `~`
  (conjugate), `__real__`/`__imag__`, `__builtin_complex`/`creal`/`cimag`/
  `conj`, constant folding and static/local initializers, and a virtual
  `<complex.h>` (`complex`, `I`, `CMPLX*`, inline math functions built on real
  libm). The Fujitsu compiler-test-suite C tests and their reference outputs
  were the reference for the implementation. Added
  `tests/frontends/c/test_complex.py` and `--complex-only` to the Fujitsu
  runner: 5,852 of 5,970 complex tests pass, the rest being pre-existing
  non-complex limitations, `#pragma weak`/`va_arg` tests, or last-bit/
  signed-zero differences from the reference outputs.


- **s390x target (IBM z/Architecture, Linux and z/OS)**:
  - Added `--arch=s390x`/`--arch=s390`/`--arch=systemz`, `--target=s390x-linux` and `--target=s390x-zos`, a big-endian LP64 data model, and spill-all register partitioning.
  - Added `src/arch/s390x_enc.c` (RR/RRE/RX/RXY/RSY/RI/RIL/SS/RISBG encoders, diffed byte-for-byte against `llvm-mc` for 51 instructions) and `src/arch/bitstream_s390x.c` (integer netlist emitter, literal-pool addressing, `r2`-`r6` calling convention, variadic `va_list`, 8/16/32/64-bit memory, switches, alloca, bulk copies).
  - Added `src/arch/elf64_s390x.c` for static Linux ELF64 `ET_EXEC` images with a syscall `_start`, `ET_REL` objects with `.rela.text`/`.rela.data`, initialised `.data`, `R_390_64`/`R_390_PLT32DBL` relocations, and standalone z/OS ELF objects with a parameter-list `main` wrapper.
  - Added s390x linking of C sources, objects and archives with `--link`. Linux links can supply syscall helpers and `_start`. Experimental `--zos` links support a 1 MiB static stack, `--side-deck=DLL` export lists and simulated `CODE64`/`DATA64` imports. Native GOFF and XPLINK remain unsupported.
  - z/OS narrow character and string literals are translated to EBCDIC (IBM-1047) at lex time (`src/arch/s390x_ebcdic.h`), so `"Hello, world!"` becomes `C8 85 93 93 96 6B 40 A6 96 99 93 84 5A` and `'A'` becomes `0xC1`; `char` is unsigned. Wide strings keep UTF.
  - Added `tests/s390x_sim.py` (interpreter for the emitted subset), `tests/test_s390x_enc.py`, `tests/test_s390x_object.py`, `tests/test_s390x_image.py`, `tests/test_s390x_literals.py`, `tests/test_s390x_link.py` and `make test-s390x`. See `docs/s390x-target.md` and the target roadmap. Floating point, SIMD, atomics, TLS, register allocation, native dynamic linking and z/OS XPLINK remain future work.

- **IA-32 MS-DOS protected-mode target (`--target=i386-dos`)**:
  - Added a compact MZ `.EXE` writer and real-mode startup stub (`src/arch/bm_x86.c`, `src/arch/dos32_stub.asm`/`.inc`, `tools/gen_dos32_stub.py`) that loads a command-line ROM file (default `GAME.GB`) into a reserved 64 KiB conventional-memory window, patches a GDT whose selector bases equal the load-segment linear address, performs a direct ring-0 `CR0.PE` switch (no DPMI host required), enters 32-bit protected mode at offset `0x700`, and cleanly returns to real mode to restore VGA text mode and terminate via `INT 21h AH=4Ch`.
  - Added DOS32 fixup relocation support to the IA-32 emitter so code, string-pool, data-arena and absolute labels are patched as offsets relative to the load base.
  - Added `examples/c/gameboy/gb_dos.c`, a protected-mode Game Boy front end with VGA Mode X (320x200x256 planar, two pages, vertical-retrace CRTC page flipping), per-page dirty shadows for tear-free flicker-free output, LCD-off frame-counter/progress display calibrated to the 21,286-frame Mandelbrot LCD-on point, automatic LCD-off turbo plus hold-`Tab` turbo, `fast`/`render N`/`vga` options, DMG DAC palette ports, keyboard-controller scancode input, ROM loading from the boot-info block and DOSBox hash/status output; guarded the 1 MiB `gb_rom_store` in `gb_core.c` with `GB_CORE_NO_ROM_STORE`.
  - Added `examples/mandelbrot_dos32.c`, a native 32-bit VGA mode 13h Mandelbrot demo (Q8.8 fixed point, 320x200, 48 iterations, DAC palette, vertical retrace, optional `hold` until Esc, VGA-readback FNV-1a output) with `make dos32-mandelbrot` / `dos32-mandelbrot-run` targets.
  - Added `make gb-dos`, `make test-dos32-dosbox`/`test-dos32`, and `tests/backends/dos32/test_dos32_dosbox.py` covering MZ structure, 64-bit smoke code, native VGA Mandelbrot full/reduced-size buffer hashes, Mode X CRTC/plane readback verification, `fast`/`render N` modes, and Mandelbrot/`dmg-acid2` state + framebuffer hash parity against native `gb_cli`.
- **TLS final gaps: TLSDESC codegen, x86-64 Mach-O TLV, and PE DLL TLS**:
  - CFabric now accepts `-mtls-dialect=desc` (and maps `gnu2` to the same
    mode) and emits TLSDESC code and relocations for x86-64 GNU2, AArch64,
    and RISC-V `desc` in executables, shared libraries and relocatable
    objects. The generated accessors add the thread pointer to the resolver's
    TP-relative result; covered by Linux QEMU tests for all three targets.
  - Self-contained x86-64 Mach-O executables now emit `__thread_vars` /
    `__thread_data` TLV metadata, `MH_HAS_TLV_DESCRIPTORS`, per-thread export
    trie entries, dyld `__tlv_bootstrap` binds and TLVP lea fixups, tested
    under Rosetta.
  - Windows x64 and IA-32 PE images now use the loader-written TLS module
    index (`_tls_index`) and support TLS in DLLs with base relocations; tested
    under Wine with DLL TLS state. ARM64 PE remains module-0 executable-only;
    cross-module/extern TLS imports remain unsupported, and x86-64 Mach-O
    dylib TLS is still unimplemented.
  - BSD VM boot retries (`CF_BSD_RETRIES`) now cover all boot helpers, not
    only DragonFly.
  - Rebased onto the concurrent linked-file TLS fixes on main; ELF32 hosted
    executables export their global symbols for `dlopen` interposition, while
    hosted ELF32 IE shared TLS is validated via `LD_PRELOAD` (glibc rejects
    initial-exec TLS against a dynamically loaded DSO definition).
- **TLS matrix completion: i386 ELF32 and IA-32/ARM64 PE TLS**:
  - Hosted i386 ELF32 executables and shared libraries now support TLS with
    `PT_TLS`, `STT_TLS` symbols, GOT slots and `R_386_TLS_TPOFF` dynamic
    relocations; covered by Linux QEMU pthread and `dlopen` tests and
    structural ELF32 checks.
  - Windows IA-32 PE32 and ARM64 PE32+ executables now emit `.tls` templates
    and TLS directories; IA-32 accesses TLS through `FS:[0x2C]` and is
    runtime-tested under Wine, while ARM64 accesses it through the TEB `x18`
    pointer and is structurally tested.
  - FreeBSD x86-64 QEMU validation was run against the new TLSDESC loader
    check; FreeBSD 14.5's loader rejects `R_X86_64_TLSDESC` (relocation type
    36), so the optional runtime test now skips that loader cleanly.
  - PE DLL TLS remains unsupported (executables use module index 0), as do
    x86-64 Mach-O TLS and CFabric `-mtls-dialect=desc` codegen.
- **TLS completion and cross-format parity**:
  - Deduplicated GOT `tls_index`/TLSDESC descriptor pairs per symbol in
    x86-64 ELF images and RV64 links (AArch64 already shared them), with a
    structural dedup test.
  - Extended the optional BSD QEMU suite with compiler TLSDESC shared/exe/client
    artifacts for FreeBSD/NetBSD, added fast unit tests for the BSD VM helpers
    (gzip/deb/firmware cache/FAT16/retry), configurable DragonFly boot retries,
    and native AArch64/RV64 JIT TLS coverage (including extern `errno` on
    Linux).
  - Self-contained Mach-O arm64 executables and dylibs now emit
    `__thread_vars`/`__thread_data` TLV templates, per-thread export-trie
    flags, `MH_HAS_TLV_DESCRIPTORS`, dyld `__tlv_bootstrap` binds and TLVP
    address fixups; tested with pthread isolation, dylibs and multi-TU links.
  - Hosted ELF32 ARMv7/RV32 executables and shared libraries now emit PT_TLS,
    `STT_TLS` symbols, per-TLS GOT slots and ARM `R_ARM_TLS_TPOFF32` /
    RISC-V `R_RISCV_TLS_TPREL32` dynamic relocations; ARMv7 is runtime-tested
    in QEMU (including pthreads and `dlopen` shared TLS), with RV32
    structurally tested.
  - Windows x64 PE32+ executables now emit `.tls`/TLS-directory metadata and
    access TLS through the TEB pointer at `GS:[0x58]`; Wine tests cover
    initialization and local thread-local variables.
  - Remaining limits are documented: i386 hosted TLS and non-x64 PE TLS,
    x86-64 Mach-O TLS, and CFabric `-mtls-dialect=desc` codegen are not
    implemented; ELF32 hosted TLS is ARMv7/RV32 only and extern TLS remains
    unsupported there.
- **TLSDESC and compiler TLS object interop**: the self-contained ELF64
  linkers now accept TLSDESC relocations from compiler-generated objects on
  x86-64 (`R_X86_64_GOTPC32_TLSDESC`/`TLSDESC_CALL`, Clang
  `-mtls-dialect=gnu2`), AArch64 (`R_AARCH64_TLSDESC_ADR_PAGE21`/
  `LD64_LO12`/`ADD_LO12`/`CALL`, Clang's default) and RV64
  (`R_RISCV_TLSDESC_HI20`/`LOAD_LO12`/`ADD_LO12`/`CALL`, GCC/Clang desc).
  Each TLSDESC reference gets a 16-byte GOT descriptor pair filled by
  `R_X86_64_TLSDESC`/`R_AARCH64_TLSDESC`/`R_RISCV_TLSDESC`, including x86-64's
  `_TLS_MODULE_BASE_` and `R_X86_64_DTPOFF32` local-static sequence. OpenBSD
  rejects TLSDESC objects because its loader has no dynamic TLS support.
  Added optional Clang/GCC TLSDESC object tests in the Linux QEMU runtime
  suite (shared `dlopen` and executable), and updated docs/changelog.
- **Dynamic TLS, GNU `__thread`, block-scope static TLS and AArch64/RV64 JIT TLS**:
  PIC objects (`-fPIC -c`) and shared libraries on Linux/FreeBSD/NetBSD/DragonFly
  now use general-dynamic TLS: 16-byte GOT `tls_index` pairs with
  `R_X86_64_TLSGD`/`R_AARCH64_TLSGD_*`/`R_RISCV_TLS_GD_HI20` relocations and
  DTPMOD/DTPOFF (DTPREL) dynamic relocations, calling `__tls_get_addr`. This
  allows shared libraries that define or reference TLS to be loaded with
  `dlopen` without `LD_PRELOAD`; executables and non-PIC objects retain the
  initial-exec path. NetBSD's swapped AArch64 DTPMOD/DTPREL encodings are
  handled explicitly. OpenBSD remains initial-exec/static-offset because its
  `ld.so` lacks dynamic TLS support. Added GNU `__thread` parsing,
  block-scope `static _Thread_local`/`__thread` definitions (including the
  frontend TLS lowering fix for local statics), and JIT per-thread TLS blocks
  for AArch64 and RV64 via `cf_jit_tls_addr`. Extended Linux and BSD QEMU suites
  with `dlopen` dynamic TLS, `-fPIC` object links and thread-isolation checks;
  updated documentation.
- **RV64 BSD startup/runtime parity and VM coverage**: RV64 BSD ELF
  executables now use native crt startup conventions instead of Linux
  `__libc_start_main`: FreeBSD calls `__libc_start1` with `environ`/
  `__progname`, NetBSD calls `_libc_init` and initializes `environ`,
  `__progname` and `__ps_strings`, and OpenBSD calls `_csu_finish`, emits
  `PT_PHDR` and the OpenBSD `PT_NOTE` ident record required by the kernel.
  Added FreeBSD and OpenBSD RV64 QEMU runtime coverage (including TLS
  executables/object links and FreeBSD shared TLS preload) using OpenSBI +
  U-Boot, plus a generated FAT16 seed path for OpenBSD RV64 because its
  RAMDISK lacks CD9660. Added structural startup metadata checks for all RV64
  BSD profiles, including NetBSD. Updated `docs/bsd-vm.md`.
- **Self-contained ELF64 initial-exec TLS (x86-64, AArch64, RV64)**:
  self-contained Linux/BSD executables, multi-TU/object links and shared
  libraries now emit `PT_TLS`, `.tdata`/`.tbss` templates, `STT_TLS` dynamic
  symbols, initial-exec TLS GOT slots and TPOFF/TPREL relocations. Linux and
  FreeBSD/NetBSD/DragonFly use dynamic TLS relocations; OpenBSD executables
  resolve their GOT slots to static TP-relative offsets because `ld.so` rejects
  dynamic TLS relocations, and OpenBSD shared TLS objects are structurally
  emitted but not preloaded in runtime tests. Added QEMU coverage for pthread
  isolation, cross-TU/object TLS and shared TLS preloads, plus structural BSD
  TLS checks for x86-64, AArch64 and RV64. Updated `docs/elf-vm.md`,
  `docs/bsd-vm.md`, `docs/x86-64-status.md` and `docs/rfc/safetyplan.md`.
- **Phase 3 initial-phase exit audit**: verified the frozen Swift S1–S13b
  subset with a clean `-Werror` build, fast/oracle tier, expanded Q2 gate,
  malformed/fuzz suite under ASan/UBSan, runtime capability suite, RTL tier
  (cold and cached), synthesis/budget tier, and Wasm/AOT smoke checks. Added
  the initial-phase readiness matrix to `docs/M10_RELEASE_READINESS.md` with
  supported features, diagnostics/limits, measured Verilog/LUT/code-size/test
  costs, cache behavior, and explicit post-phase exclusions.
- **Phase 2 verification and conformance infrastructure (item 4)**:
  moved Swift test programs into `tests/frontends/swift/fixtures/` with
  `expected.json`; split the Swift suite into `--tier fast|rtl|synth|all`
  Makefile targets (`test-swift`, `test-swift-rtl`, `test-swift-synth`,
  `test-swift-all`) with `SWIFT_TEST_JOBS` parallel workers and a
  content-addressed cache under `build/test-cache/` (invalidated by source,
  options, compiler stamp or tool version; `--refresh-cache` bypasses). Expanded
  `tests/frontends/micro/test_micro_q2.py` into a multi-program corpus under
  `tests/frontends/micro/q2/fixtures/` covering scalar/control flow, aggregates,
  strings/arrays and recursion across Swift/Lisp/TypeScript, with native
  oracles, diagnostic source-excerpt checks and Swift/Lisp Verilator parity.
  Added native code-size budgets to `tests/performance/rtl_budgets.py`.
- **Phase 2 frontend modularization, diagnostics and fuzzing (item 3)**:
  split `src/frontend/swift/swift.c` into `swift_lex`, `swift_types`,
  `swift_generics`, `swift_lower`, `swift_expr`, `swift_aggregates`,
  `swift_stmt`, `swift_defs`, `swift_diag`, and a small `swift.c` pipeline
  without changing emitted IR/Verilog. Added shared micro diagnostics in
  `src/frontend/diag.c` preserving `path:line: language: message` plus source
  excerpt and optional column caret, wired into Swift/Lisp/TypeScript; moved
  Swift limits to `swift_limits.h`; added `SW_MAX_NESTING` and literal
  overflow checks to turn malformed/deep input into diagnostics; fixed Lisp
  reader overflow UB and regenerated `src/ir/lisp_core_unit.inc`. Added
  `tests/fuzz/fuzz_micro.py` and `make test-micro-malformed` with fixed
  malformed cases, diagnostic-format checks and deterministic mutations;
  verified under ASan/UBSan.
- **Phase 2 shared block memory and RTL scaling (items 1–2)**:
  added reusable `cfrt_pool8_alloc` (bounded 8-byte-aligned word arena),
  `cfrt_block_copy8` and `cfrt_block_fill8` runtime capabilities, with helper
  cores that stay out of the inline pass and work across native, Wasm and RTL.
  Swift's object/field arenas and dynamic/large constant copies now use these
  shared helpers, with explicit `OP_BREAKPOINT` traps on arena exhaustion;
  existing `cfrt_pool_*` keeps its documented four-byte ABI. Added Verilog
  lowering for `OP_BREAKPOINT` and fixed an O(nodes × calls) duplicate
  call-result update loop in `src/fpga/verilog.c`. Added capability tests and
  `tests/performance/rtl_budgets.py` (`make test-rtl-budgets`) with fixtures;
  the generic-protocol RTL fixture fell from 6,240 to 3,437 Verilog lines and
  Yosys synthesis from ~27s to ~18s.
- **Swift S13b generic protocol methods and defaults**: protocol requirements
  may declare generic methods with protocol bounds, same-type equalities and
  associated-type specialization; protocol extensions may provide matching
  generic default implementations. Existential calls infer requirement type
  arguments and dispatch via the existing tag switch, while each conformer's
  generic implementation or generic default is instantiated and memoized per
  type argument vector (including mutating requirements on value conformers).
  Conformance validation matches generic signatures, constraints and
  equalities; generic methods on actors, generic defaults over unresolved
  protocol associated types, and standard-library protocols remain outside the
  slice. Added oracle, diagnostic, native, Verilator and Yosys tests and docs.
- **Swift S13a generic initializers**: added `init<U: P>(...) where ...` on
  concrete and generic classes, including protocol constraints, same-type
  equalities and associated-type projections. Concrete class calls infer
  initializer type arguments; generic class calls accept explicit outer type
  arguments or infer both enclosing and initializer type arguments from
  initializer parameters; generic class initializer bodies see substituted
  outer parameters plus their own generic parameters. Duplicate/overloaded
  initializers, struct/actor generic initializers and recursive generic
  layouts remain diagnosed; added oracle, diagnostic, native, Verilator and
  Yosys tests and updated docs.
- **Swift S12a nested optional aggregates**: added arbitrary nested optional
  chains over `String` and `[Int]` (`String??`, `[Int]??`, `.some(nil)`,
  `.some(.some(v))`) across locals, parameters, returns, methods/protocols,
  generic fields, stored fields and enum payloads. Storage masks payload
  copies by all optional tags, `==`/`!=` recurse through tags to content
  comparison, and `??`, bindings, switch patterns and printing handle nested
  chains. Optional aggregate actor fields remain diagnosed; added oracle,
  diagnostic, native, Verilator and Yosys tests and updated docs.
- **Swift S12b mutable field lvalues**: added String/array field lvalues for
  concrete and generic structs/classes, including optional fields through
  `field!` and nested `!!` chains: element assignment, mutating array methods,
  nested struct/class paths and String `+=`. Field mutations copy the live
  field block into a private writable arena block and commit pointer/count,
  preserving struct copy independence and class alias visibility. Rvalue field
  mutation, actor fields, `inout` aggregate fields, array element compound
  assignment and non-mutating `self` mutation remain diagnosed; added oracle,
  diagnostic, native, Verilator and Yosys coverage and docs.
- **Swift S11a optional String and array values**: added `String?` and
  `[Int]?` locals, parameters, returns, methods/protocols, generic fields and
  stored fields/enum payloads with nil, optional binding, `??`, force unwrap,
  content-aware optional equality and quoted optional String printing. Payload
  copies reuse bounded string/array storage; optional fields materialize
  through the field arena. Nested optional aggregates and optional aggregate
  actor fields remain diagnosed; added oracle, diagnostic, native, Verilator
  and Yosys tests.
- **Swift S11b generic completeness**: added generic methods inside generic
  types with per-instance header replay and both enclosing/method type
  environments, `where` same-type equality constraints (`T.Assoc == Type`,
  `T == U`) validated at instantiation, and associated-type inference from
  conformers' property/method requirement signatures (with conflict
  diagnostics). Generic initializers inside generic types and existential
  protocols with associated types remain diagnosed; added oracle, diagnostic
  and native tests plus updated docs.
- **Swift S10a/S10b stored String and array fields, enum payloads and protocol
  properties**: added `String` and `[Int]` stored fields to concrete and
  generic structs/classes, enum payloads, and protocol properties with tagged
  dispatch get/set. Field construction/assignment materializes immutable
  arena blocks sized by live count, preserving value semantics across copies,
  mutating methods, generic instances, and field assignments; reads/returns
  and method calls reuse existing copy/return paths. Added array printing
  (`[1, 2, 3]`) and quoted String fields inside container printing. Diagnosed
  in-place field mutation/mutating array methods on fields, actor fields,
  tuple/optional aggregates and field element assignment; added swiftc-oracle,
  diagnostic, native, Verilator and Yosys tests and updated docs.
- **Swift S9b array method parameters and returns**: added `[Int]` parameters
  and returns to concrete struct/enum/class methods (including mutating value
  methods, class initializers and protocol requirements/defaults/dispatch),
  with private bounded parameter copies at entry, aggregate return-buffer
  transport, per-call-site returned-array copies and value semantics through
  generic method/type instances (`T = [Int]`). Fields, enum payloads, protocol
  properties, tuples, optionals, `inout` method parameters and actor methods
  remain diagnosed.
- **Swift S9a String method parameters and returns**: added `String`
  parameters and returns to concrete struct/enum/class methods (including
  mutating methods, class initializers and protocol requirements/defaults),
  with private bounded copies at entry, per-call-site returned-string copies
  and support through generic method/type instances and associated types
  (`T = String`). String fields, enum payloads, protocol properties, tuples,
  optionals and actor methods remain diagnosed. Fixed tagged protocol dispatch
  for fieldless value conformers so zero-width `self` values do not shift
  arguments; added swiftc-oracle, diagnostic, native, Verilator and Yosys
  tests and updated docs.
- **Swift S8d constrained generics and associated types**: added protocol
  constraints on generic parameters (`<T: P>`, `T: P & Q`, `where T: P`),
  protocol `associatedtype` declarations with optional protocol constraints,
  conformer `typealias` mappings, and `T.Item` projections in generic
  signatures/bodies and generic types. Constraint conformance and associated
  type aliases are validated and substituted at monomorphization, with
  conformer method/property validation using substituted requirement types;
  protocols with associated types are rejected as existential types. Diagnosed
  unknown protocols, non-conforming instantiations, missing/wrong associated
  type mappings, unsupported `where` equalities and projections of unconstrained
  parameters; added swiftc-oracle, diagnostic, native, Verilator and Yosys tests;
  updated docs.
- **Swift S8c generic types**: added monomorphized generic structs, classes and
  enums with inferred constructor type arguments and explicit `Box<Int>(...)` /
  `Maybe<Int>.just(...)` forms. Type templates are parsed into skeletons and
  instantiated into concrete layouts, enum payloads and method/init cores with
  existing per-instantiation field/payload/method limits; generic struct print
  names match Swift's `Box<Int>(...)` form. Diagnosed missing/wrong/excess type
  arguments, type parameters inside generic type arguments, generic methods
  inside generic types, recursive layouts and substituted String/array fields
  and enum payloads; added swiftc-oracle, diagnostic, native, Verilator and
  Yosys tests; updated docs.
- **Swift S8b generic methods**: generic methods on concrete structs, enums,
  and classes, including mutating struct/enum methods and class methods. Calls
  infer type arguments from method arguments and memoize concrete method cores
  with the existing receiver+arguments call path, mutating write-back and
  return-buffer layouts; recursive generic methods and generic-calling-generic
  methods work. Diagnosed generic methods on protocols/actors/extensions,
  generic initializers, explicit method type arguments and the instance cap;
  added swiftc-oracle, diagnostic, native, Verilator and Yosys tests; updated
  Swift/runtime/roadmap/M10 docs.
- **Swift S7e string methods round 2**: added `.contains(_:)` substring search,
  ASCII `.uppercased()` / `.lowercased()`, Foundation-style
  `.replacingOccurrences(of:with:)` (left-to-right non-overlapping replacement,
  empty pattern unchanged) and string `+=`. All are bounded memory loops that
  reuse the existing string storage/concat path and clamp to 64 characters, so
  no runtime capability or backend change was added. Case conversion is ASCII
  only; `replacingOccurrences` is not in the Swift standard library, so its
  tests are native/RTL while the stdlib methods are in the swiftc oracle.
  Diagnosed wrong arity/type/receiver uses and unsupported string compound
  operators; added diagnostics, native, Verilator and Yosys tests; updated
  Swift/runtime/roadmap/M10 docs.
- **Swift S8a generic free functions**: added generic free functions with 1–4
  unconstrained type parameters, inferred type arguments at call sites and
  memoized monomorphized instances (capped at 64). Instance bodies are emitted
  after top-level code with each type parameter substituted into a concrete
  type, so locals, arrays, strings, structs, `inout` parameters, recursion and
  generic-calling-generic reuse the existing free-function lowering; each
  instance is an ordinary core with no runtime capability or backend change.
  Operations are checked per instantiation (`twice` works for `Int` and
  `String`, fails for `Bool` through the existing `+` diagnostic), a documented
  permissive divergence from Swift's generic constraints. Diagnosed explicit
  type arguments, generic types/methods, constraints, composite type-parameter
  signatures, `inout T`, unbound/conflicting inference and the instance cap;
  added swiftc-oracle, diagnostic, native, Verilator and Yosys tests; updated
  Swift/runtime/roadmap/M10 docs.
- **Swift S7d string interpolation and `String(Int)`**: added `"\(expr)"`
  string interpolation (multiple parts, nested interpolation, calls and
  comparisons) for `Int` and `String` expressions, plus `String(Int)` decimal
  formatting. Integer formatting writes digits backwards with the existing
  unsigned divide/modulo ops and interpolation reuses the bounded string concat
  path, so no runtime capability was added. The lexer keeps an interpolated
  literal as one token so definition-skipping passes stay in sync and the
  parser re-scans chunks on demand. Diagnosed interpolation of other types and
  wrong `String(...)` arity; added swiftc-oracle, diagnostic and Verilator/Yosys
  tests; updated Swift/runtime/roadmap/M10 docs. Also disabled Yosys FSM
  detection on wires in the test suites' synthesis runs to avoid an upstream
  Yosys 0.72 FSM-extraction assertion.
- **Swift S7c string parameters and returns**: free functions can take and
  return `String`; each parameter is copied into a private 64-character buffer
  at entry, returns carry pointer plus count through the aggregate return
  buffer, and the caller copies a returned string into per-call-site storage so
  repeated calls in one expression stay independent. Strings in class, struct,
  enum, protocol and actor methods, protocol requirements and string fields
  remain diagnosed. Added swiftc-oracle and Verilator/Yosys tests for string
  helpers, value semantics and nested calls; updated Swift/runtime/roadmap/M10
  docs.
- **Swift S7b string output**: `print` of a String (literal, variable,
  concatenation or temporary) now emits each character, with the separators
  and trailing newline of a string-containing print written the same way, so
  native output matches `swiftc` byte for byte. Natively the characters go
  through libc `putchar`; in RTL the Verilog backend turns each call into a
  simulation-only `$write("%c")` and returns 0 in synthesized hardware,
  mirroring `printf`, so output appears in Verilator and costs no LUTs or BRAM.
  Numeric prints keep their `PRINTF=` diagnostic form. Added swiftc-oracle
  output tests, a raw-text Verilator check and Yosys synthesis of a printing
  kernel; updated Swift/runtime/roadmap/M10 docs.
- **Swift S7a ASCII String values**: added the `String` type with ASCII
  literals and `\n`/`\t`/`\r`/`\0`/`\\`/`\"`/`\'` escapes, value-semantics
  locals and copies, `+` concatenation (clamped to the 64-character storage,
  with constant overflow diagnosed), lexicographic `==`, `!=`, `<`, `<=`, `>`
  and `>=`, plus `.count`, `.isEmpty` and `hasPrefix`/`hasSuffix`. All
  operations are bounded memory loops, so no runtime capability was added.
  Diagnosed print of a String, interpolation, `\u{...}` escapes, non-ASCII
  literals, optional strings, string parameters/returns, string fields/enum
  payloads/tuples/protocol properties, unsupported methods and `+=`. Added
  swiftc-oracle, diagnostic, native, Verilator and Yosys tests and updated
  Swift/runtime/roadmap/M10 docs.
- **Swift S6e dynamic array members and methods**: added `isEmpty`,
  `first`/`last` (`Int?`) and `contains(_:)`, plus the mutating methods
  `append(_:)`, `insert(_:at:)`, `removeLast()`, `remove(at:)` and
  `removeAll()` on array variables; count changes from a mutating call update
  the receiver and, through an `inout` parameter, the caller's length via the
  S6f write-back. Appends and inserts are guarded by the 64-element physical
  storage (growth is dropped) and empty or out-of-range operations are guarded
  no-ops returning `0`, both documented divergences from Swift. Added
  diagnostics for property/method misuse, receiver temporaries, wrong arity
  and types, unsupported members and use of a `Void` result; added
  swiftc-oracle, native, Verilator and Yosys tests for growth, insertion,
  removal, membership and empty-array edges, and updated Swift/runtime/roadmap/
  M10 docs.
- **Swift S6f whole-array `inout` replacement**: assigning a new array to an
  `inout [Int]` parameter (`a = [7, 8, 9]`, `a = src`, `a = make()`) now copies
  into the caller's storage and writes the live count back through the
  aggregate return buffer, so the caller sees the new length and elements after
  the call, including through nested forwarding, multiple inout parameters,
  early returns, self-recursive fills and functions with aggregate returns. A
  variable that has been
  passed `&` loses its literal capacity for later constant-index and slice
  diagnostics, since the callee can change the length. Added swiftc-oracle,
  native, Verilator and Yosys tests for same-length, shorter and longer
  replacement plus a diagnostic for assigning a non-array; updated
  Swift/runtime/roadmap/M10 docs.
- **Swift S6d `inout [Int]` array parameters**: free functions can declare
  `inout [Int]` parameters and callers pass `&array`; the callee borrows the
  caller's pointer and live count instead of copying, so element writes,
  `.count`, `for-in` and slices see and update the caller's storage, and a
  borrowed parameter can be forwarded to another inout callee. Added diagnostics
  for missing/extra `&`, non-array and element borrows, whole-array
  reassignment of an inout parameter, overlapping inout arguments, and `inout`
  on methods, protocol requirements, actors or non-array types; added
  swiftc-oracle, diagnostic, native, Verilator and Yosys tests and updated
  Swift/runtime/roadmap/M10 docs.
- **Swift S4d protocol extensions and default methods**: added
  `extension P { func ... { ... } }` default implementations for existing
  protocol requirements, with tag-dispatch fallback when a class, struct or
  enum conformer omits the method. Defaults may call other requirements on
  `self`, and concrete-value calls resolve through the same fallback. Added
  diagnostics for non-requirement extension methods, duplicate defaults,
  signature mismatches, constraints and mutating defaults; added swiftc-oracle,
  diagnostic, native, Verilator and Yosys tests and updated Swift/runtime/
  roadmap/M10 docs.
- **Swift S6c ranges, for-in and array slices**: added `a..<b` / `a...b`
  ranges, `for i in range`, `for x in array`, and `a[lo..<hi]` /
  `a[lo...hi]` bounded zero-based slice copies. Range loops lower to the
  existing branch machinery; array iteration uses the pointer/count array
  representation, and slices reuse the array copy path. Constant invalid slice
  bounds and oversized slice results are diagnosed. Added swiftc-oracle,
  diagnostic, native, Verilator and Yosys tests for range/array iteration and
  slice copies; updated Swift/runtime/roadmap/M10 docs.
- **Swift S6b array parameters and returns**: array values now carry a live
  count alongside their storage pointer, enabling `.count` at runtime and
  `[Int]` parameters/returns on free functions. Callees receive private bounded
  copies of array parameters, so mutation stays local, and array returns travel
  as pointer/count pairs through the aggregate return buffer. Added
  swiftc-oracle, diagnostic, native, Verilator and Yosys coverage for sums,
  identity returns, nested array calls and parameter-copy behavior; updated
  Swift/runtime/roadmap/M10 docs.
- **Swift S6a bounded arrays**: added `[Int]` literals, explicit array
  annotations, `.count`, dynamic subscript reads/writes and value-semantics
  copies using fixed per-declaration storage in the data arena. Constant
  out-of-bounds indices are diagnosed; dynamic accesses use the documented
  hardware subset semantics. Arrays lower to 64-bit memory loads/stores and
  reach Verilator/Yosys in non-actor programs, while arrays in actor programs,
  fields, enum payloads, tuples, optionals, parameters/returns and dynamic
  collection APIs are diagnosed. Added swiftc-oracle, diagnostic, native,
  Verilator and Yosys tests; updated Swift/runtime/roadmap/M10 docs.
- **Swift S5d queued actor calls**: added correlated request/reply tokens and
  an eight-entry pending table so top-level `async let` sends without waiting
  and `await` can collect results out of order. Actor dispatcher replies now
  echo the request token; the reply mailbox is depth 32 so eight pending calls
  plus a synchronous wait cannot deadlock against request backpressure.
  Re-executing a looped `async let` site waits for its previous token, and
  top-level scope completion drains unawaited calls before the dispatcher stop.
  Added swiftc-oracle diagnostics and native/Verilator/Yosys tests for queued
  calls, out-of-order awaits and loop-reused sites; updated Swift/runtime/
  roadmap/M10 docs.
- **Swift S4c mutating value methods and protocol properties**: added
  `mutating func` on structs/enums with write-back of updated `self` plus
  result through the return buffer, nested field receivers, enum whole-value
  reassignment and value-semantics copies. Protocols now support `var x: T
  { get }` / `{ get set }` requirements and `mutating func` requirements,
  validated against stored class/struct fields and dispatched by type tag with
  reboxing for struct/enum existential mutation and in-place class updates.
  Added swiftc-oracle, negative-diagnostic and Verilator RTL tests; updated
  Swift docs, roadmap, M10 and CHANGELOG.
- **Swift S5c multi-instance actors**: actor construction sites now allocate
  independent hardware instances with per-instance request mailboxes,
  flattened dispatcher state slots and runtime instance handles; aliases share
  the same instance. The dispatcher scans ready mailboxes from a rotating
  cursor matching the `cfrt_actor_next` round-robin policy; Verilog's channel
  bound was raised to 16. The subset caps four instances per declaration and
  eight total. Added swiftc-oracle, negative-diagnostic, Verilator and Yosys
  tests for independent state and aliases; updated Swift/runtime docs, roadmap
  and CHANGELOG.
- **Swift S5b actors**: added `actor` declarations with flattened stored state,
  explicit `init`, actor-isolated methods, top-level construction/`await`
  method calls and helper calls. Calls serialize through `cfrt_actor_*`
  mailboxes (method header plus low/high 32-bit `Int` words), with a shared
  `__actor_dispatch` FSMD keeping per-actor state slots and a reply mailbox.
  Native runs the dispatcher in a pthread; RTL lowers `main` plus the
  dispatcher as pipeline kernels with one `cf_fifo_*` mailbox per actor and a
  reply channel. Field isolation, top-level call rules, single instance per
  declaration, self-calls and non-Int message signatures are diagnosed.
  Added swiftc-oracle, negative-diagnostic and native/Verilator actor tests;
  updated Swift/runtime docs, roadmap and CHANGELOG.
- **Actor runtime (S5a)**: added `cfrt_actor_init`, `cfrt_actor_send`,
  `cfrt_actor_recv`, `cfrt_actor_ready` and `cfrt_actor_next` as actor-facing
  capabilities over the existing channel ports and lowered scheduler body.
  Natively they reuse the concurrent mailbox ring; in RTL they lower to the same
  `cf_fifo_<name>` ports with `ready` mapped to `count != 0`, adding no duplicate
  BRAM or arbiter, and both scheduler spellings share one lowered body per
  translation unit. Added `tests/backends/fpga/test_actor.py` (native threads,
  Verilator parity, backpressure, stateful round-robin scheduling, synthesis),
  mailbox edge tests in `tests/rt/test_rt_caps.py`, `make test-actor`, suite/docs
  wiring, and updated runtime docs, roadmap and CHANGELOG. Measured on iCE40:
  311 LUTs / 2 BRAM for one mailbox; 1,472 LUTs / 6 BRAM for three actors plus
  the scheduler.
- **Swift S4b.2 struct/enum protocol conformers**: struct and enum declarations
  can now carry conformance lists and non-mutating methods with an implicit
  flattened `self`; method calls work on concrete values and protocol dispatch
  handles class, struct and enum tags. Struct/enum protocol conversions box the
  flattened value in the bounded object arena and load it back for dispatch;
  mutating methods/self assignments and protocol properties are diagnosed.
  Added swiftc-oracle, negative-diagnostic and Verilator/Yosys tests and updated
  Swift docs/roadmap/CHANGELOG.
- **Swift S4b protocols**: added protocol declarations with method
  requirements, class conformance lists (`class C: P, Q`), signature
  validation, and protocol-typed locals, fields, parameters, returns and
  optionals. Protocol values carry a class tag and pointer; method calls
  dispatch dynamically across conforming classes and support aggregate returns
  through result slots. `.some(Rect(...))` optional conversion to a protocol
  optional is supported. Added swiftc-oracle, negative-diagnostic and
  Verilator/Yosys protocol tests; updated Swift docs, roadmap, M10 and
  CHANGELOG.
- **Swift S4a reference classes**: added `class` declarations with stored
  fields, explicit `init`, methods with an implicit `self`, field reads/writes,
  method calls, nested class/struct field paths, class optionals, and `===` /
  `!==` identity comparisons. Instances are pointer values allocated from a
  bounded 512-word bump arena in global data memory (no deallocation/ARC);
  field access uses the existing volatile 64-bit memory path, so classes work
  natively and in Verilator RTL. Added swiftc-oracle, negative-diagnostic and
  Verilator/Yosys class tests; updated Swift docs, roadmap and M10.
### Fixed

- **x86-64 Linux kernel bring-up** (see [docs/linux-kernel-boot.md](docs/linux-kernel-boot.md)):
  a purely CFabric-compiled `allnoconfig` bzImage now boots through all
  initcalls to the expected `VFS: Unable to mount root fs` panic; with
  an initramfs, `/init` execs, prints its marker and powers off. Fixes
  along the way:
  PC32 asm branch/call relocs carrying the −4 addend; `_Generic`
  controlling-expression rollback of the full synth state (stale
  `s_var_wire` aliased discarded node ids); `__aligned(N)` no longer
  truncating through `uint8_t` (256 became 0); symbolic `%c[func]`
  operands emitting direct calls instead of register-indirect through a
  clobberable staging register; symbolic `"m"` asm operands encoded
  RIP-relative in object output (correct inside copied
  `.altinstr_replacement` sections); writer `chunk_base` using absolute
  `.text` offsets for plain-text chunks; speculative asm-label symbols
  for never-emitted chunks no longer shadowing real definitions;
  `.skip` pad insertion shifting boundary labels by sequence (was
  producing `instrlen=0` alternative entries that skipped rel32 fixups);
  `movabs` to r8–r15 using REX.B instead of REX.R; `__cleanup__`
  (guard unlocks) running on block and return exits instead of being
  dropped; and stack-slot reuse via a cursor/high-water split so frames
  no longer grow monotonically across scopes and synth-inlined calls;
  calls to weak empty definitions no longer eliminated (the kernel's
  `__weak trap_init` stub in `init/main.c` swallowed the real
  `trap_init`, leaving most IDT gates pointing at the early handlers
  in NX-marked init text — exec died with `bad pmd`/double faults;
  empty-body elimination, synth inlining and optimizer pure-call
  reasoning now skip preemptible callees).
  Follow-up fixes on the way to the VFS panic: `CONST - 0` synth
  identity fold returning the zero RHS (dropped `THREAD_SIZE` from
  `task_pt_regs`, putting PID 1's stack on a live SLUB page);
  64-bit inline-asm `"i"` immediates truncated to imm32 instead of
  `movabs` (corrupted `__d_lookup` via the `runtime_const_ptr` fixup
  offset); `__cleanup__` destructors missing on for-loop fallthrough
  exit (leaked `fwnode_link_lock`, deadlocking driver probing); and an
  assembler audit against the GAS x86-64 testsuite (string-op matcher
  eating `movsx`, plain `movzx/movsx/movsxd` forms, literal-register
  sizes clobbered by mnemonic suffixes, `cmovb` hardcoded 32-bit,
  missing `0x67` address-size prefix, baseless SIB forms, moffs
  selection, and loud range checks instead of silent imm truncation).
  Two more on the exec path: the branching ternary coerced its false
  arm to the true arm's type instead of the common type (truncating
  `DEFAULT_MAP_WINDOW` in `TASK_SIZE_LOW` and failing execve with
  `-EFAULT`), and `__transparent_union__` was ignored entirely, so
  `release_pages` dereferenced its by-value union argument as if
  passed by reference and indexed the page array from its first
  element's value. And the preprocessor collected a phantom empty
  argument for `()` invocations of pure-pack variadic macros, so
  `COUNT_ARGS()` returned 1 instead of 0 and every 2-arg `strscpy()`
  in the kernel expanded to the 3-arg form with size 0
  (`console_setup` copied nothing, so the serial console never
  matched `console=ttyS0`).
  Regression coverage in `tests/core/test_correctness_fixes.py` (257 checks).
- **cfpkg kernel linux build: make-free kernel pipeline**
  (`tools/cfpkg/kernel.c`): `cfpkg kernel linux build <srcdir>`
  generates the Phase 1 config output and all generated headers
  (bounds/asm-offsets via gcc `-S` plus the sed-offsets transform,
  `timeconst.h` via a C reimplementation of `timeconst.bc`,
  syscall headers, asm-generic wrappers, uts/compile headers —
  all byte-identical to kbuild's), builds the vDSO and realmode
  images (including a C reimplementation of `vdso2c`), enumerates
  TUs and effective flags from the Kbuild files with a small
  make-evaluator subset (verified against the oracle tree's
  `.cmd` records: 678 C TUs, flag sets match 678/678), compiles
  them in-tree with cfabric/gcc under a `-j` fork pool, links
  composites and `built-in.a` (internal `ar`), runs the multi-pass
  kallsyms link (identity-token generator; final `vmlinux` +
  `System.map`), and assembles the bzImage (compressed kernel via
  the internal gzip/mkpiggy/objcopy tools, setup image, and a C
  reimplementation of `tools/build`). The resulting bzImage boots
  to the `/init` marker and to the VFS panic, like the
  Kbuild+shim build; clean-build timings (distclean + restored
  `.config` each): cfpkg 10.9 s wall at `-j32` / 73.7 s at `-j1`,
  vs GCC/kbuild 17.5 s / 151.4 s and CFabric/kbuild-shim
  12.0 s / 99.8 s (per-phase breakdown under
  `CFPKG_KERNEL_TIMING=1`; details in `docs/linux-kernel-boot.md`).
  Remaining external pieces: GNU `ld`, gcc for `.S`/cpp steps, one
  `objcopy` strip step, and objtool/sorttable (not yet run).
- **Global `__aligned(N)` truncated through `uint8_t`** (again):
  `gv->alignment = (uint8_t)al` in the global and static-local
  registration paths truncated 4096 to 0, so the vDSO
  `__aligned(PAGE_SIZE)` image landed unaligned in `vmlinux` and
  glibc walked garbage program headers from the vDSO mapping
  (`#GP` in `_dl_non_dynamic_init` on the very first `/init`
  instructions — the kernel exec itself was correct). Fixed to
  `uint16_t` at both sites; regression coverage in the
  correctness suite (257 checks).
- **cfpkg builtin initramfs: fix `nod` rdev parsing (console ENXIO)**:
  `gen_initramfs_inc` read major/minor from the wrong words of
  `nod` lines in `default_cpio_list` (device-type word taken as
  major), generating `/dev/console` with rdev (0,5) instead of
  (5,1). The kernel's `filp_open("/dev/console")` then failed
  with ENXIO in most cfpkg boots (the external initrd's correct
  node cannot replace the builtin one) -- this was the
  long-standing intermittent console warning, misattributed to
  a compiler miscompile/timing race. Fixed to words[6]/words[7]
  with an nw>=8 check; boots now print the /init marker 3/3.
- **Template batch stage 2c (general prefix sharing, default on)**:
  cfpkg groups TUs by flag signature plus their common leading
  `#include` (clean top-of-file, guarded header resolved via the
  TU's `-I` path; 182 groups / 449 TUs in the bootable config) and
  passes it as `cfabric --batch-template-include <hdr>`; the
  parent lexes it after the forced includes (Pass A only via the
  new `cf_synth_program_decls_only`), the child's re-include
  collapses via the guard, and the extra line does not count in
  forced-line padding so TU `__LINE__` matches fresh compiles.
  Children redo Pass B over template+TU bodies (retention now
  recomputed from cleared `reachable` marks), keeping objects
  byte-identical: 758/758 (minus timestamp objects) vs per-TU
  compiles, boots clean both modes. `-j1` compile-tus
  49.40s -> 44.12s, `-j32` wall 9.12s -> 8.84s (user CPU
  70.7s -> 64.0s). `CFPKG_BATCH_TEMPLATE=0` opts out.
- **Template batch mode (stage 2b, opt-in)**: `cfabric
  --batch-template` lexes+synths the forced-include prefix
  once, snapshots lexer state, then forks per TU from stdin
  TSV jobs; children append tokens/text after the template's
  (macro table, string pool, line map, counter carry over),
  skip registry resets via a transient-only synth reset, and
  padding replicates fresh-compile line numbers. Verified
  byte-identical on 588 comparable objects of a 654-TU group
  (0 diffs). cfpkg wires it behind `CFPKG_BATCH_TEMPLATE=1`
  (signature groups split into ~2x`-j` chunks, missing outputs
  fall back to the per-TU pool). Measured roughly neutral
  (forced prefix only: `-j1` compile-tus 48.95s -> 49.60s,
  `-j32` wall unchanged at lower CPU), so it is off by
  default; general prefix snapshots are the remaining step.
  A pp-buffer realloc guard (256MB upfront reserve + base
  pointer check) protects template token pointers.
- **`cfabric --batch-jobs` (stage 2a batch plumbing)**: TSV job
  file (`<src>\t<out>\t<flags...>`), one forked child per job
  running the full CLI parser; parent never compiles, children
  start pristine, outputs identical to standalone invocations
  (verified). Job lines are read fully before forking (children
  inheriting the shared FILE stream would rewind its offset on
  exit). Stage 2b template-state sharing (forced-prefix
  snapshot + selective reset) is documented in
  `docs/linux-kernel-boot.md` as the follow-up requiring the
  synth reset audit.
- **Synth: hash-indexed param-const and func-body lookups**:
  `record_param_consts` no longer linearly scans all tracked
  (core,param) pairs per call site (open-addressing index,
  validated against live entries), and the empty-body callee
  check in `finish_call_by_name` uses a core_id->body hash index
  (rebuilt per TU generation) instead of scanning all bodies.
  Sampled objects byte-identical; correctness suite 257/257.
- **Preprocessed-include cache experiment (reverted)**:
  per-file pp-text caching with macro-delta replay and
  consulted-set agreement was implemented behind
  `CF_PP_CACHE_DIR`, including a variadic-index fix
  (`macro_set_variadic_index`) and `CF_LEX_TRACE` phase timers
  (kept). Exact-state entries were correct but cross-TU hit
  rates were too low (entry state depends on per-TU include
  history; ~24 variants per hot header, agreement + recording
  overhead exceeded savings: warm builds slower than uncached),
  and a canonical-segment variant (blanking already-seen nested
  includes on replay) could not be made sound in reasonable
  effort. The cache was removed; `CF_LEX_TRACE` remains.
- **cfpkg headers phase: fork-pool parallel generation**:
  independent header tasks (syscalls, asm wrappers, orc_hash,
  crc32table, inat, initramfs, shipped copies, vt tables,
  capflags) run concurrently bounded by `-j`, then bounds.h
  and timeconst.h in parallel, respecting the ordering
  barriers (wrappers/syscalls before bounds; timeconst before
  asm-offsets). Headers phase 2.07 s -> 1.85 s at `-j32`;
  `-j1` unchanged (sequential in-process). cfpkg tests 82/82,
  full build boots to the VFS panic.
- **cfpkg kernel tool gzip: real DEFLATE**: fixed-Huffman
  LZ77 compressor (hash chains) replaces stored blocks, with
  stored fallback for incompressible input. `vmlinux.bin`
  32.5 MB -> 4.8 MB (system `gzip -9`: 4.0 MB), bzImage
  ~30 MB -> 4.8 MB; roundtrip verified with system gzip and
  the kernel decompressor (boot to VFS panic) on random, empty
  and kernel inputs. cfpkg tests 82/82.
- **Flop propagation: sparse meets**: successor meets iterate only
  slots/cond-keys changed since the block's last transfer
  (bitsets) or touched by it, instead of all nslots/ncond per
  edge. Verified byte-identical across all 768 non-timestamp
  kernel objects; serial compile-tus 49.30 s -> 48.95 s.
- **Flop propagation: lazy IN->OUT copy-on-write**: block transfers
  alias OUT to the IN row until the first write materializes the
  copy (same for cond state), skipping the per-transfer memcpy on
  write-free blocks. Opt time on flop-heavy TUs down ~15%
  (maple_tree 430ms -> 367ms, page_alloc 165ms -> 145ms);
  sampled objects byte-identical, suite 257/257.
- **Compile time: flop worklist, slot map, var-cache bounds**:
  serial (`-j1`) kernel compile-tus dropped 67.85 s -> 49.30 s
  (total cfpkg wall 73.7 s -> 54.8 s; `-j32` 10.9 s -> 9.1 s,
  CPU 145 s -> 106 s) with sampled objects byte-identical.
  `fold_flop_consts` now runs a worklist fixpoint (re-transfer
  only on IN change; analytic pop cap; epoch-tagged snapshots,
  rewrite pass unchanged), a direct slot->index map, one-pass
  dead-write precomputation, and two-pass condition-key
  collection. Speculative-parse variable-cache snapshots copy
  only `[0, num_locals)` instead of all 16384 slots (~30% synth
  time on sampled TUs); branch-time cache invalidation and
  function-entry resets now cover only the high-water mark of
  slots ever allocated (seeded once, updated on every flush);
  the per-callsite `CF_PARAM_DEBUG` env probe is cached. A
  sparse-meet variant of the flop worklist was tried first and
  reverted when per-transfer copies dominated; it landed later
  once copies/resets went lazy (see the sparse-meets entry).
  Per-phase/per-core diagnostics:
  `CF_LINK_TRACE`, `CF_OPT_TRACE`, `CF_FLOP_TRACE`. Measured
  phase profile (40-TU sample): lex 36%, synth 41%, opt 20%,
  PnR 2%; header-only variants show most lex/synth is repeated
  header processing — persistent batch workers sharing parsed
  header state are the remaining structural step (stage 2a
  fork-batch plumbing has landed; stage 2b template sharing is
  blocked on token-index coupling, see the batch-jobs entry).
  Tightening the
  flop size cap is not viable (skipped folds leave THP helper
  references undefined).
- **cfpkg kernel build: distclean completeness and phase timing**:
  building from a `make distclean` tree exposed generated files
  the oracle tree's leftovers had masked; the driver now also
  generates `orc_hash.h` (SHA1 of the `orc_types.h` excerpts,
  implemented in C), `lib/crc32table.h` and
  `drivers/tty/vt/consolemap_deftbl.c` (tree hostprogs),
  `arch/x86/lib/inat-tables.c` (the tree's awk script),
  `arch/x86/kernel/cpu/capflags.c` (mkcapflags.sh),
  `usr/initramfs_inc_data` (newc writer for the default cpio
  list; non-empty `CONFIG_INITRAMFS_SOURCE` is rejected
  explicitly), and restores every `*_shipped` file kbuild would
  copy. Header generation order was fixed (asm-generic wrappers
  and syscall headers before bounds/asm-offsets; `timeconst.h`
  before `asm-offsets.s`), enumerated objects with no source
  now warn loudly instead of being skipped silently, and the
  inner compressed payload is now correctly a stripped ELF
  (`objcopy -R .comment -S`, plus relocs appended when
  `CONFIG_X86_NEED_RELOCS=y`) instead of a raw binary, which the
  decompressor's `parse_elf` rejects. `CFPKG_KERNEL_TIMING=1`
  prints the per-phase breakdown used for the timing matrix
  above. Note both build systems intermittently flake in
  `/init` startup (console-open race / signal crash) with
  byte-identical objects apart from timestamps — a pre-existing
  layout-sensitive nondeterminism, not a pipeline difference.
- **cfpkg kernel: Linux config Phase 1 and internal binary tools**
  (`tools/cfpkg/kernel.c`): a new `cfpkg kernel` command group — the
  umbrella for kernel targets, with Linux-specific pieces under
  `kernel linux`. `kernel linux config <srcdir>` generates
  `include/generated/autoconf.h` and `include/config/auto.conf` from
  `<srcdir>/.config` following kbuild's `confdata.c` rules exactly
  (tristate `m` → `_MODULE`, raw unquoted strings in `auto.conf`,
  unset symbols omitted), verified set-identical to kbuild's output
  on the allnoconfig tree. `kernel tool ar` (deterministic GNU ar with
  symbol index and long-name table), `kernel tool objcopy-binary`
  (PT_LOAD LMA layout and named sections, ELF32/ELF64),
  `kernel tool gzip` (stored-block streams), and `kernel tool
  mkpiggy` replace the external binutils helpers of the kernel image
  pipeline; each is byte-identical to its GNU/kernel counterpart on
  the tested inputs (archives, `vmlinux`, `setup.elf`, the 30MB
  `vmlinux.bin`). Regression coverage in `tests/cfpkg/test_cfpkg.py`
  (`test_kernel_tools`). An in-process `--c-batch` compile mode was
  prototyped and dropped: no measurable speedup over sequential
  per-TU processes on representative kernel TUs, and later TUs in
  one process drifted from single-TU objects due to cross-TU
  frontend state — see `docs/linux-kernel-boot.md`.

- **C compatibility from Fujitsu compiler-test-suite**: fixed static-local
  induction-variable miscompilation, mixed-type SIMD copy vectorization, and
  unsigned SIMD bound underflow; added K&R function definitions, old-style
  prototype behavior, local mixed declarators, `auto`, aligned struct
  typedefs, `_Float16`/`__fp16` compatibility, `<memory.h>`, `labs`,
  `ulong`/`uint`/`ushort`, `__GNUC__` compatibility macros, `_Pragma`,
  `#ident`, wide/multi-character constants, and deeper conditional nesting.

- **6502/65816 backend correctness**:
  - `OP_MUX` and `OP_MUX_CMP_IMM` selected on the wrong operand (`in0` instead of `in2`), and `OP_MUX_CMP_IMM` read its immediate from `next`, which PnR overwrites with a spill slot.
  - Local arrays and structs now work on the 6502: `OP_STACK_ADDR` reserves `local_mem_bytes` in the frame and `OP_ALLOCA` carves dynamic storage from the software stack.
  - `OP_UXTW`/`OP_UXTH`/`OP_SXTW`/`OP_SXTH`/`OP_SXTB` conversions are implemented instead of silently dropped, fixing `unsigned int` round trips.
  - 65816-specific: variable shifts shifted the shift count instead of the value, signed comparisons were emitted unsigned, and `<=`/`>=` boolean materialisation was wrong near equality.
- **C99 conformance from c-testsuite**: fixed integer-literal typing, `#line`
  macro expansion/`__LINE__` mapping, `#pragma push_macro`/`pop_macro`, macro
  rescanning and pasted-token boundaries, unbraced `switch` bodies, mixed
  file-scope function/object declarators, qualified/function-type parameter
  declarators, attributes in grouped abstract declarators, forward enum tag
  completion, zero-size empty structs, `_Generic` const qualification and
  calls, struct/union `va_arg`, and overlapping pointer initializers in the
  object writer.

- **AArch64 C codegen: ABI argument clobbered by emitter scratch**: PnR's
  4b-abi coalescing could park an FP argument producer directly in `d0` (or an
  integer one in `x6`/`x7`), but the ARM64 emitter uses `d0..d2` and `x6`/`x7`
  as scratch for spilled operands/results of later argument expressions. In
  `examples/c/raytracer.c` the shadow-ray origin in `d0` was overwritten while
  evaluating the next arguments, so shadow tests missed and 4,211 of 64,000
  floor pixels rendered unshadowed (`25364125` vs the correct `25701928`).
  ARM64 ABI coalescing now skips those scratch registers; `raytracer.c` matches
  Clang byte-for-byte on ARM64 (JIT and `-o`), and the 53-program differential
  suite still passes.
- **Rust frontend: large `static mut` arrays, slice-element field assignment,
  and static-array index typing**: static arrays over 8 KiB silently lost
  their inline storage (writes vanished, reads returned 0); field assignment
  through an indexed `&mut [Struct]` parameter wrote through the `(data, len)`
  descriptor instead of the data pointer; and the index expression of a
  `static mut` array assignment was never type-checked, so a nested read like
  `A[B[i] as usize] = v` lowered to index 0. All three fixed with regression
  tests in `tests/frontends/micro/test_microrust.py`.
- **AArch64 object-only ELF/Mach-O links**: reset stale `init_core_id` /
  `main_core_id` state in the shared Mach-O/ELF merge path so linking only
  `.o` files no longer calls text offset 0 as a synthetic global initializer
  core. This fixes side-effecting first functions (for example TLS `bump()`
  tests) being invoked before `main` on BSD AArch64 links.
- **Verilog reserved keyword module names**: module emission now mangles
  function/core names that are Verilog keywords or illegal identifiers into
  stable, collision-free `cf_*` names (including collisions with an existing
  `cf_*` core), and testbench top modules/instances use the safe name. This
  fixes Swift functions named `use`, `input`, `wire`, `module`, etc. in RTL;
  added a Verilator regression test with keyword-named Swift functions and an
  existing `cf_use` collision.

### Added

- **SCC mutual-recursion RTL area rows**: `tools/rt_area.py` now synthesizes
  Swift mutual-recursion designs alongside self-recursion. On iCE40,
  `swift IR (mutual even/odd 10)` measures 2,557 LUTs / 8 BRAM and
  `swift IR (mutual locals 4)` measures 1,928 LUTs / 8 BRAM; on Spartan-6 LX9
  they are 1,936 LUTs / 4 RAMB (+1,826 over empty) and 1,506 LUTs / 2 RAMB
  (+1,396). `docs/rt-runtime.md` and `docs/rt-roadmap.md` record the rows and
  the wider merged-core activation-frame cost.
- **Swift optional constructor expressions**: added `.some(...)` and `.none`
  expressions, including nested `.some(nil)`, `.some(.none)` and
  `.some(.some(v))` context conversion, typed `.some(5)` inference, function
  arguments/returns, struct fields, assignments and `??`. Unqualified `.none`
  resolves either to optional nil or to a payload-free enum `none` case based
  on target type; qualified enum cases remain available. Added swiftc-oracle,
  negative-diagnostic and Verilator tests, and updated Swift
  docs/roadmap/CHANGELOG.
- **Swift multi-clause conditions and `while let`**: `if` and `while`
  conditions now parse comma-separated clauses combining optional binding
  (`let`/`var`, tuple patterns and type annotations) and boolean conditions,
  evaluating left to right and stopping on the first failure. Later clauses can
  use earlier bindings; `while let` rebinds and rechecks each iteration and
  keeps `break` working. Added swiftc-oracle, negative-diagnostic and Verilator
  tests for multi-clause `if let` and `while let`, and updated Swift
  docs/roadmap/CHANGELOG.
- **Swift Bool type and boolean formatting**: added a distinct `Bool` type with
  `Bool` type syntax (including `Bool?`/`Bool??`), boolean-typed `true`/`false`
  literals, comparisons, unary `!`, `&&`/`||` and function parameters/returns.
  Conditions now require `Bool` and arithmetic requires `Int` with explicit
  diagnostics, while `print` formats booleans as `true`/`false` (and
  `Optional(true)`/`Optional(false)`/`nil`). Switch on `Bool` is diagnosed;
  optional Bool switch patterns work. Added swiftc-oracle, negative-diagnostic
  and Verilator boolean-condition tests; updated Swift docs/roadmap/CHANGELOG.
- **Micro direct-IR Q2 conformance gate**: added
  `tests/frontends/micro/test_micro_q2.py` (`make test-micro-q2`) covering Lisp, Swift
  and TypeScript. It verifies source/line diagnostics with empty stdout on
  failure, compares a shared checksum kernel against `swiftc -O`,
  `cfrt_lisp_vm`, and Node/Bun/Deno (explicit `SKIP` when a host is absent),
  and checks native-to-RTL checksum parity for Lisp and Swift in Verilator.
  TypeScript's lack of RTL lowering is checked as a diagnostic and reported as
  a documented SKIP. Wired into `make test`, `test-portable`, `test-par`, the
  FPGA CI job, docs/frontends Q2 evidence, and docs/M10.
- **Swift optional binding destructuring and nested optional patterns**:
  `if let` / `if var` now accept patterns, including nested tuple
  destructuring and type annotations (e.g. `if var ((a, b), c) = ...`).
  Switch pattern matching is now recursive across optionals, enums and tuples,
  supporting `.some(.just(let v))`, `.some(.nothing)`, `.some(nil)`,
  `.some(.some(let v))`, `.some((let a, let b))` and `.some(.some(1))`, in
  addition to the existing flat patterns. Nested optional types (`Int??`) are
  parsed and optional promotion wraps inner optionals correctly. Added
  swiftc-oracle and Verilator tests and updated Swift docs/roadmap.
- **Swift short-circuit operators and optional switch**: `&&` and `||` now
  lower through control-flow blocks, evaluating the RHS only when required
  (including chained/nested conditions and side-effectful calls). `switch` now
  accepts optional scrutinees with `case nil`, `.none`, `.some(let x)`,
  `let x?`, `_?` and scalar optional literal patterns like `1?`, binding
  flattened struct/tuple/enum payloads when matched. Unsupported optional
  patterns diagnose clearly. Added swiftc-oracle and Verilator tests for both;
  updated Swift docs and roadmap.
- **Swift S2 completion: tuple assignment destructuring, non-scalar `print`,
  and SCC-based RTL mutual recursion**: tuple patterns can assign existing and
  nested variables (`(a, b) = (b, a)`) with right-hand-side values captured
  before writes. `print` now handles multiple arguments, structs, tuples,
  payload-free and payload enums (including labeled fields), and optionals in
  Swift's textual format; nested structs use the canonical unqualified name.
  On RTL, each strongly connected component of scalar 64-bit cores is merged
  into one `__cf_scc_*` core with an entry selector and per-function wrappers,
  reusing the explicit recursive stack for `even`/`odd` and non-tail mutual
  calls with live locals and external helper calls. Unsupported SCC shapes
  still diagnose rather than instantiate a cyclic module graph. Tests compare
  the new S2 cases against `swiftc -O` and run mutual RTL in Verilator (also
  checked with Yosys).
- **Explicit hardware stack for recursive Lisp and Swift on RTL**:
  - Lisp (`src/frontend/lisp/lisp_ir.c`): when the call graph has a cycle on
    `--verilog`, the whole function set lowers into one core with a 32-frame
    activation-record stack in core-local BRAM. Each record holds the 8 frame
    slots, the statically sized value stack and a return call id; `fp` is a
    32-bit flop slot, calls advance it and jump to the callee entry, returns pop
    and dispatch through a call-id chain, and tail calls copy arguments down
    and reuse the record. Stack accesses are volatile so the optimizer preserves
    ordering. The native/object direct cores are unchanged. Verified in
    Verilator against native with no `cfrt_lisp_vm` module for `(fact 10)`
    (deeper than the VM's 8-frame bound), `(fib 8)`, mutual `even`/`odd`, a
    1000-iteration tail loop and `bench/lisp/rule110.lisp` (vectors + tails).
  - Swift (`src/fpga/verilog.c`): self-recursive cores emit a synchronous
    single-port `rec_mem` call stack (32 frames) with FSMD push/pop/dispatch
    states; each frame saves every flop slot, every cross-block wire register
    and the return call id, and the return state restores the caller before
    writing the call result. `fact(10)` and two-call `fib(8)` match native in
    Verilator. `tests/frontends/lisp/test_lisp.py` and `tests/frontends/swift/test_swift.py` now cover
    these RTL paths.
- **Swift S2 frontend** (`src/frontend/swift/swift.c`):
  - `switch` on `Int` or a payload-free enum, with `case` lists (`case 1, 2:`),
    `.enumCase` patterns, `default` (must be last), `break` (also in `while`)
    and no fallthrough;
  - payload-free `enum` declarations with sequential case values;
  - optionals: `Int?`/enum/struct optionals, `nil`, `if let`/`if var`, postfix
    `!`, `??`, `== nil`/`!= nil`, optional equality, optional parameters and
    returns. Represented as a tag wire plus flattened payload wires, so
    `Int.min` stays a normal value;
  - flattened value-semantics `struct`s, including nested structs, optional
    fields, nested field assignment, whole-struct copy, flattened parameters
    and struct returns through a transient global return buffer;
  - tuples `(T1, T2)` with literals, `.0`/`.1` access/assignment, flattened
    parameters/returns and declaration destructuring (`let (a, b) = ...`,
    nested patterns, `_`);
  - payload-carrying enum cases (`case circle(Int)`, `case rect(Int, Int)`),
    constructors `Shape.circle(4)` / `.circle(4)`, and switch bindings
    `case .circle(let r):` / `case let .just(x):`; payload enums flatten as a
    tag wire plus the largest payload and work as fields/parameters/returns;
  - two-pass signature collection lets functions be called before their
    definition and supports mutually recursive functions natively; RTL refuses
    mutual recursion with a diagnostic instead of emitting cyclic modules.
    Tuple assignment destructuring and non-scalar printing remain outside the
    subset.
  - The four S2 snippets are compared against `swiftc -O` in `test_swift`, the
    five benchmark kernels keep the oracle checksums, and recursive Swift now
    synthesizes to RTL (`rec_mem`) instead of being refused.
- **Backend recursion graph guard**: `src/fpga/verilog.c` now makes the
  call-graph memory analysis cycle-safe and rejects mutual-recursion SCCs with a
  clear diagnostic before emitting cyclic module instantiations.
- **Recursive RTL area rows**: `tools/rt_area.py` now synthesizes recursive
  direct-IR designs too: Lisp `fact 10` at 2,369 LUTs / 4 BRAM on iCE40 (803
  LUTs / 2 RAMB on LX9) and Swift `fib 8` at 1,246 LUTs / 4 BRAM (903 / 2 on
  LX9), both from the explicit call stacks.
- **Core-local memory in block RAM, mixed local/external memory, and XC6SLX9
  (Mimas V2) area rows**: `src/fpga/verilog.c` now emits a core's local memory
  as a synchronous single-port RAM with one wait state per load/store (a
  sub-word store reads and merges in the wait state), so Yosys infers
  `SB_RAM40_4K` on iCE40 and `RAMB8BWER` on Spartan-6 instead of registers.
  A core can keep its private stack frame in local BRAM while pointer
  parameters/globals still use the external memory port; escaped stack
  addresses fall back to shared memory. The Lisp VM's frame/call stack/globals/
  heap now land in 4 BRAM: base VM 6,323 -> 4,623 LUTs (fits iCE40 UP5K and
  LX9), capture 8,470 -> 6,544 LUTs; the 64 x u32 local-array probe is 316 LUTs
  and 4 BRAM (was 1,727 LUTs and 0 BRAM with the asynchronous read).
  `tools/rt_area.py` adds `synth_xilinx -family xc6s -flatten` and prints LX9
  LUTs/RAMB/LUTRAM next to iCE40 per row, plus the 5,720-LUT/11,440-FF/32x18Kb
  budget and the page's ~30-80 LUT calibration examples. `mixed_local_bram`
  exercises a pointer parameter and a private local array at once in
  `test-fpga-hls`, and `test-rt` asserts the VM's frame infers block RAM.
- **`bench/lisp/rule110.lisp`**: a 16-cell, 8-generation Rule 110 tape using
  vectors, bitwise ops and tail loops; its checksum (49282) matches
  `bench/c/rule110.c` in both the IR path and the VM oracle. `make-vector` now
  zeroes the allocated words in both VMs (the first version read uninitialized
  C locals in the VM, which the IR path's zeroed data arena did not).
- **Lisp vectors** (`make-vector`, `vector-ref`, `vector-set!`; opcodes 26–28):
  a caller-owned 64-word bump-allocated heap inside the VM (out-of-range reads
  zero, writes are ignored), the same primitives in the capture VM, the CORE
  evaluator (lists of fixnums) and the direct IR lowering (a global data-arena
  heap plus a bump counter, bounds-checked with branches). The first lowering
  cost base VM 5,144 -> 6,323 LUTs and capture 7,330 -> 8,470 (the zeroing loop
  included) because the frames/heap were register-backed; the block-RAM entry
  below brings them to 4,623 / 6,544 LUTs with 4 BRAM. The direct IR program
  still folds to a few LUTs. `bench/lisp/rule110.lisp`
  matches `bench/c/rule110.c` at 49282 in the IR path and the VM oracle; the
  VM zeroes vector words on allocation (and its area table row records that).
- **Lisp bitwise operations** (`&`, `|`, `^`, `<<`, `>>`): new opcodes 21–25 in
  the VM and capture evaluator, compiled by `lisp_core.c` and lowered directly
  by `lisp_ir.c` (`OP_AND/OR/XOR/SHL/LSR`, shifts masked to 5 bits, `>>` logical
  on the 32-bit word). `LISP_NAME_BASE` moved to 24 so the fixed-symbol table
  has room for the new names. Cost: base VM 4,588 -> 5,144 LUTs, capture VM
  6,666 -> 7,330; facts/fib rows updated in `docs/rt-runtime.md`.
- **Swift frontend S1** (`src/frontend/swift/swift.c`, `--lang=swift`): a minimal
  Swift subset lowered directly to CFabric IR -- no C and no VM. `func` becomes
  a core, locals/parameters are flop slots, `if`/`while` are labels, calls are
  `OP_CORE_CALL`/`OP_ARG`; `Int` is 64-bit like swiftc. Supports functions,
  `let`/`var`, `if`/`else`, `while`, `return`, arithmetic/comparisons and
  `print`, including recursion. The five kernels in `bench/swift/` match swiftc
  and the Lisp/Scheme/C checksums through `tools/oracle.py`, which now has a
  `swift IR` row. `make test-swift` covers it; `FRONTENDS` gains `swift`.
- **Tail calls in the Lisp VM and IR lowering** (`LISP_OP_TAILCALL`, `OP_CORE_TAIL`):
  a call in tail position (function body, `if` arm, `let` body) reuses the
  current frame and return address instead of pushing one, so a loop written as
  tail recursion runs at depth 1 in the VM (`(loop 100000 0)` returns the sum)
  and as a self jump in the lowered native core. Non-tail recursion keeps its
  existing bound in the VM; the capture dialect does not tail-call. Cost in the
  base VM: about 90 LUTs (4,499 -> 4,588 for a two-word program); the capture
  evaluator is unchanged.
- **Lisp lowers directly to IR** (`src/frontend/lisp/lisp_ir.c`): the bytecode
  compiler's words are now translated to the compiler's own IR instead of
  emitting C around the interpreter. One CFabric core per Lisp function plus
  `main`; the bytecode stack is symbolic inside a block and materialized into
  flop slots at block boundaries, with a stack-depth pass that refuses a join
  with two different depths. The lowering handles numbers, arithmetic,
  comparisons, `if`, `let`, `set!`, calls/recursion and guarded division
  (zero divisor yields zero without speculating the divide). Closures fall back
  to the bytecode VM, which remains the oracle and the fallback; recursive RTL
  calls now use the explicit hardware stack above; `CF_LISP_VM=1` forces the
  VM. A non-recursive program no longer
  mentions `cfrt_lisp_vm` in its RTL: `(sq 7)` synthesizes to 5 LUTs against
  4,588 for the VM at the time (4,623 with the block-RAM frame; see the price
  table), and native
  `(fib 30)` runs within a small factor of clang in `tools/oracle.py`, which
  compares the five benchmark kernels against clang, gcc, swiftc and Chez with
  identical checksums.
- **The `.lisp` frontend** (`src/frontend/lisp/`, `CF_LANG_LISP`): cfabric now
  accepts Lisp source directly. The reader and bytecode compiler are the same
  ordinary C the catalog carries, included in the compiler under renamed entry
  points and run **at compile time**; the emitted program is C whose only
  runtime dependency is `cfrt_lisp_vm` (or `cfrt_lisp_vm_capture` when it
  closes over a frame), a `LOWERED` capability. So
  `cfabric examples/lisp/fact.lisp` prints 120 and
  `cfabric --verilog --tb examples/lisp/fact.lisp` reports `PRINTF=120` and
  `RESULT=120` in Verilator, from one source. A form
  outside the bytecode subset fails the compile with its line and text instead
  of returning zero, and `;` comments are now part of the reader. New
  `make test-lisp` (native at both optimization modes, inline `--lang=lisp`,
  Verilog, and the refusal), in `test-portable`.
- **A measured price for every capability** (`tools/rt_area.py`, `make
  rt-area`): one small complete kernel per capability, synthesized with Yosys
  `synth_ice40`, with an empty harness as the baseline. The table in
  `docs/rt-runtime.md` shows `cfrt_crc32` at +49 LUTs, the scheduler at +90, the
  base Lisp VM at +4,396 for a two-word program and +4,452 for `(fib 8)` —
  ~85% of an iCE40 UP5K — the capture evaluator at +6,563, and the PORT channel
  cheaper than the inlined ring because the queue moves into BRAM.
- **Functions as values** (`src/runtime/lisp/lisp_core.c`, `lisp_isa.h`): a
  function's name in value position now emits its *index*, and a call whose
  operator is a parameter or a variable becomes a dispatch — the compiler tests
  the value against each function of the right arity and puts a direct `CALL` in
  each arm, with `POP`s and a zero when nothing matches. So `(define twice
  (lambda (f x) (f (f x))))` and `(twice sq 3)` = 81 run **in Verilator**, on a
  base machine, which still has no indirect call and no tagged words: eight
  functions is a short enough list to test, and the tests are bytecode. `POP` (opcode 14) is
  the one new instruction, for the path where nothing matches.
  Cost: 4,516 LUTs for the largest program in the suite, against 4,335 before;
  the same `(fib 8)` design measured 3,524 before the divider and 4,397 then.
  Capture followed as a separate capability (above), so this price belongs to a
  program that does not close over a frame.
- **Captured closures, as a second evaluator** (`src/runtime/lisp/lisp_vm_capture.c`,
  `cfrt_lisp_vm_capture`): a lambda that reads an enclosing frame now compiles to
  `CAPTURE`/`CLOSURE` opcodes and a tagged value (`n << 1` for a fixnum,
  `environment << 9 | function << 1 | 1` for a closure), so a number can never be
  mistaken for a captured frame. The environments are a 16-word bump array in the
  VM; a call carries an environment word; two live closures from the same
  creation site keep two frames, a closure passed to another function finds its
  own environment, and nested closures work. `(twice (addn 3) 4)` is 10 in
  Verilator. The base evaluator measured **4,499 LUTs** for a two-word program at
  the time (4,588 after tail calls);
  the capture one is **6,666 LUTs** for two live closures, so it is a separate
  LOWERED capability: `cfrt_lisp_captures` (a new CORE query) reports the dialect
  and the frontend names only the machine it needs. `set!` through a captured
  binding is out and is reported, not guessed at. The instruction word is now
  five opcode bits and a 27-bit payload, because opcode 15 is `CALLABLE` and a
  four-bit field could not name it.
- **The scheduler's decision** (`src/runtime/sched.c`, `cfrt_sched_next`):
  Phase G's missing mechanism, as a `LOWERED` capability rather than a new kind.
  It returns the first ready bit at or after `start`, wrapping once —
  `0xFFFFFFFF` when nothing is ready — and the caller advances `start` past each
  grant, which is the whole of round-robin. The readiness mask comes from the
  channels, so the queues are also the bookkeeping. Three producers and one
  scheduler drain twenty-four items over three queues and report eight grants
  each (**888**) natively with four pthreads and in Verilator, at **790 LUTs and
  0 BRAM** for the three-actor design. It is policy, not a kernel: the FSMD is
  the program's loop and each actor is a `case`, so there is no context to save.
- **Division, and two bugs it exposed** (`src/runtime/lisp/lisp_isa.h`,
  `lisp_vm.c`, `lisp_core.c`): `DIV` and `MOD` complete the arithmetic, so
  `(/ 100 7)`, `(% 100 7)`, `(/ -7 2)` = -3 and `(gcd 1071 462)` = 21 all run on
  the circuit. The VM keeps **one** division site and derives the remainder from
  the quotient, so both cost one pass through the sequential divider; the divider
  costs about 800 LUTs (4,335 against 3,536 for the largest program), paid whether
  a program divides or not. Division by zero is defined as zero on both sides
  rather than inherited from the hardware.
- **`let` and `set!`, on the same frames** (`src/runtime/lisp/lisp_core.c`): a
  `let` binding is a frame slot the compiler allocates — inits are emitted in the
  enclosing scope and the names enter the slot table only afterwards, so bindings
  are parallel and an inner `let` shadows a parameter of the same name; the slot
  ends with the body. `set!` is a `STORE` followed by the `LOAD` that makes the
  expression worth the assigned value, and it writes through the binding cell, so
  a global changed inside a function stays changed — `(bump)` twice moves `g`
  from 5 to 7 in Verilator. The `CORE` evaluator implements both (mutation in
  place, parallel binding) and remains the oracle. No new opcode, and the
  differential grew from three programs to eight, each checked three ways.

### Changed

- **x86-64 codegen: VEX/BMI2 selection, jump tables, unsigned-bounds fixes**
  (`src/arch/bitstream_x64.c`, `src/frontend/c/c_synth*.inc`,
  `src/ir/opt*.inc`): the emitter selects VEX-128 three-operand forms for
  scalar FP, vector ALU, FMA-shaped updates and compares, and DSP
  multiply-add, plus BMI2 shifts and `lzcnt`/`tzcnt` when the JIT host has
  them (hosted objects stay baseline unless `CF_X64_CPU=v3`); dense switches
  emit x64 jump tables; power-of-two signed/unsigned division and modulo
  become shifts/masks instead of `idiv`/`div`; and the counted-loop
  zero-trip, 4x-unroll and remainder paths compare unsigned bounds
  unsignedly (a loop near 2^63 was skipped). On the WSL2 Kaby Lake host the
  20-kernel matrix went from 1.189x to 1.124x vs Clang `-O3` (84.1% to 89.0%
  of `-O3` speed), with Core War 3.11x -> 1.91x, Bytecode VM 1.68x -> 1.22x,
  `fib` 1.04x -> 0.88x and Punity 1.53x -> 1.40x.
- **`--verilog` refuses an opcode it cannot emit** (`src/fpga/verilog.c`): it used
  to warn and leave `/* UNSUPPORTED */` in the RTL, so a kernel with a function
  pointer elaborates, simulates, and computes something else. A design with a
  hole is worse than no design; the compile fails now, and a must-fail kernel in
  `test_fpga_hls.py` pins it.
- **The frame is eight slots per call, not four** (`src/runtime/lisp/lisp_isa.h`):
  `let` needed the room, and the array is a register file whose address width was
  already there — one LUT more on the same design, measured A/B.
- `test-rt` reports the synthesis number of the *largest* program in the suite
  rather than whichever case happened to be written last, so the number describes
  the machine and not the test's order.

### Fixed

- **A ternary speculated a division, and x86-64 traps on that**
  (`src/frontend/c/c_synth_expr.inc`): `d ? a / d : 7` lowered both arms and
  selected, so the divide ran even when `d` was zero. Arm64's `sdiv` returns 0 and
  the program worked; x86-64's `idiv` raises SIGFPE and the process dies with no
  message. That is what failed the Linux CI job in `test-rt`: the `CORE` evaluator
  answers `(/ 5 0)` through a ternary. `expr_tokens_are_pure` now rejects `/` and
  `%`, so the ternary takes the branching path (`BRNZ` before `SDIV`). The IR-level
  if-conversion already had the rule; the frontend did not.
- **Negative literals were not negative** (`src/runtime/lisp/lisp_vm.c`): a `NUM`
  payload is 28 bits and was pushed unextended, so `-7` arrived as 2^28 - 7 —
  `(quote -7)` returned 268435449 from the circuit while the `CORE` evaluator
  said -7. `NUM` now sign-extends.
- **`<` compared unsigned** (`src/runtime/lisp/lisp_vm.c`): `(< -1 0)` was false
  on the circuit and true in the evaluator, because the compare was unsigned.
  Values are fixnums, so the compare is signed.
- **The width of a product was the width of its widest operand**
  (`src/fpga/verilog.c`): Verilog's truncating rule, not C's. With the division
  folded into constants and the callee inlined, `q * 10 + r` was computed at
  eight bits, so `pack(100, 7)` returned 142 natively and **-114** in Verilator.
  The emitter now computes the exact width of a product (sum of the factors, plus
  one for a fused addend) and caps it where C would truncate — 32 bits for `int`,
  64 for wider operands; sums get one extra bit for the same reason. Existing
  kernels measure identically, and two FPGA HLS kernels cover the shapes.

## [1.6.0] - 2026-12-14

### Added

- **A Lisp program on a circuit: variables, calls and recursion**
  (`src/runtime/lisp/lisp_isa.h`, `lisp_vm.c`, `lisp_core.c`): the evaluator
  gained a frame, a return stack and four opcodes (`LOAD`, `STORE`, `CALL`,
  `RET`), and the compiler gained what a *program* needs — a sequence of forms,
  `define` of a lambda into a global slot with a jump over the body, parameters
  as frame slots, calls by address with a compile-time arity check.
  `(fact 5)` returns 120 and `(fib 8)` returns 21 **in Verilator**, from source,
  and recursion works because a function's name is a binding rather than a
  value: closures stay out, and the `CORE` evaluator remains the oracle.
  The opcode table is now one header inlined into both generated units by
  `tools/gen_core_unit.py`, so the compiler and the machine cannot drift.
  Bounds are static — 4 parameter slots, 16 globals, call depth 8, 16 values —
  and every array is declared from them. Cost: **3,520 LUTs and 0 BRAM** for the
  recursive VM, against 2,586 for the expression evaluator it grew from.
  `make test-rt` runs the differential over seven expressions and three programs
  (`fact`, `fib`, and a global read from inside a function) three ways each.
- **Fan-out is a pattern, not a mechanism** (`tests/backends/fpga/test_fifo.py`,
  `docs/rt-runtime.md`): a subscriber gets its own channel and the producer
  writes each, so the delivery guarantee is the storage — no consumer can take a
  message meant for another — and backpressure is per subscriber. One producer
  and two subscribers, 64 items each, verified natively with three pthreads and
  in Verilator, **507 LUTs and 4 BRAM** for the pair. A kernel already supported
  several channels; what was missing was the statement and the test.
- **`LOWERED` capabilities: a C body that becomes netlist**
  (`src/frontend/c/c_pipeline.c`, `src/rt_core.c`, `src/ir/rt_caps.c`): the
  fourth realization, and the one the whole runtime story was for. Before lexing,
  the pipeline scans the program for `cfrt_` names, appends the matching bodies
  to the program's own translation unit, and compiles one TU — so the frontend
  sees ordinary functions and the HLS emitter sees one netlist. No new call
  convention, no IR merge, no second unit.
  `cfrt_lisp_vm` is the first capability on the path: the F4 bytecode evaluator
  moved from a hand-written test program into `src/runtime/lisp/lisp_vm.c`.
  The rules are the HLS subset (pointer-free, recursion-free, no libc), and the
  emitters already report violations; what it costs on native is measured: 476
  nodes, about half a millisecond, instead of one `CORE` call.
- **`cfrt_lisp_compile`: source in, bytecode out** (`src/runtime/lisp/lisp_core.c`):
  the reader and compiler are a `CORE` capability — they need text and recursion —
  while the evaluator is the lowered circuit. `if` compiles to `JZ`/`JMP` with
  backpatched targets, `quote` of a number is a constant, and unary minus gets a
  zero. One source, two execution models, one answer.
- **The Lisp runtime, and a generator for runtimes written in C**
  (`src/runtime/lisp/lisp_core.c`, `tools/gen_core_unit.py`): `cfrt_lisp_init`,
  `cfrt_lisp_eval`, `cfrt_lisp_to_int` — a reader, evaluator and result decoder
  over a caller-owned cell heap. Values are 32-bit tagged words (fixnum, cons
  index, symbol id, nil/true) because `cfrt_pool_alloc` rounds to 4 bytes and
  pointer tagging needs more; the heap is the program's array, so there is no
  allocation, no libc and no prelude — 2,768 bytes, 1.4 ms.
  `define` and `lambda` then landed on top: an association-list environment,
  closures (a cons of environment and `(params . body)`), recursion through the
  global list, and user symbols stored in the heap as `(length . chars)` and
  compared structurally — no interning table, no state outside the caller's
  cells.
  A printer finished the language slice: `cfrt_lisp_print` formats into the
  caller's buffer (snprintf-like) rather than calling `write`, so the unit stays
  freestanding and the caller owns output; lists, dotted pairs, symbols and
  negative numbers all print from the heap alone.
  Runtimes are now **written as C**, not escaped into strings:
  `tools/gen_core_unit.py` turns a source file into committed unit text, the
  same shape as the JSON and prelude generators, and `make test-rt` fails when
  it is stale. A local `#include "name.h"` is inlined rather than dropped, which
  is how two runtimes share one table without a linker. The scan and unit
  builders are group-aware, so naming one capability of a runtime brings its
  whole unit.

### Fixed

- **A non-inlined call did not pass its arguments** (`src/fpga/verilog.c`): the
  emitter pulsed `call_N_start` but never drove `call_N_arg0..`, so a callee too
  large to inline ran on zeroes. Found by growing the VM past the inlining
  budget: `cfrt_lisp_vm` became a module and the RTL returned 0 where native
  returned 120. The arguments are now taken from the `OP_ARG` nodes of the call
  site, as the printf path already did.
- **A callee's frame overlapped its caller's** (`src/fpga/verilog.c`): every
  core's local frame and every global started at the same low addresses, so a
  module-level call wrote into its caller's arrays — and a global array beside a
  local array in one function aliased (`l[3] * 100 + g[3]` returned
  `13 * 100 + 13` in Verilator). Each core now gets a region above the data
  segment, sized by the frame the frontend laid out for it, with no run-time
  cost because the base is a constant. Recursion inside a lowered body is
  unaffected: it is a loop, not a nested module.
- **The reader could not tell an empty list from a syntax error**
  (`src/runtime/lisp/lisp_core.c`): `()` was treated as a failure whenever it was
  followed by anything but `)`, so `(lambda () ...)` did not read at all. The
  reader now reports success separately from its value.
- **`if` compiled to nothing** (`src/runtime/lisp/lisp_core.c`): the arity check
  tested the third form's tag instead of the list's, so every `if` produced zero
  instructions and a numeric else-branch was rejected.
- **Every unknown name bound the same symbol** (`src/runtime/lisp/lisp_core.c`):
  an unknown identifier hashed to the fixed id of every other unknown one, so
  `(addz 1)` bound `y`.

### Changed

- **A diagnostic inside a lowered body names the capability** (`src/runtime.c`,
  `src/rt_core.c`, `src/frontend/c/c_pipeline.c`): the appended body's line range
  is registered when the body is appended, so `cfabric: cfrt_lisp_vm:82:
  unexpected token in expression` replaces a line number past the end of the
  user's file. The number counts into the capability's generated text, header
  included.
- **`--rt`, the README and `docs/rt-runtime.md` describe four capability kinds**
  rather than two, and "Why netlist, not generated C" answers `LOWERED`: the
  objections there are about a *separate* translation unit, and `LOWERED`
  appends to the program's own.

## [1.5.0] - 2026-12-14

### Added

- **Fan-in: several kernels may push one channel** (`src/fpga/verilog.c`,
  `src/ir/rt_caps.c`): up to four producers, one consumer. Natively `push` takes
  a try-lock in the channel's unused fourth header word, because the head update
  is a read-modify-write; a caller that loses reports what a full channel
  reports, so the existing `while (!push)` loop is the whole protocol and the
  kernels needed no change. In RTL the `cf_fifo_<name>` module grows one write
  port per producer and grants one writer per cycle, scanning one-hot masks from
  the last winner so grants rotate; a producer that asked and lost also sees
  `full`. Measured: 280 LUTs / 2 BRAM for one producer, **355 / 2** for two,
  **511 / 2** for three — the storage is one ring, the growth is the arbiter.
  Verified natively with three pthreads and in Verilator for two and three
  producers (8256 items each), plus latch-free synthesis.

## [1.4.0] - 2026-12-14

### Added

- **`RT_CORE`: capabilities the netlist cannot carry** (`src/rt_core.c`,
  `src/ir/rt_caps.c`, `src/frontend/c/c_synth.c`): a third realization besides
  `INLINE` nodes and `PORT` handshakes. The catalog now holds C source, and
  `cf_rt_core_prepare()` compiles it with the compiler's own C frontend into a
  fresh slice of the JIT slab before the program is compiled, then binds each
  entry point with `cf_add_symbol()` — which the resolver already consults
  first. The first capability on the path is `cfrt_mix32` (a 32-bit hash
  combine): 5 lines of C, **96 bytes** of machine code, no archive, no `-l`, no
  resolver table entry. `CF_RT_CORE_TRACE=1` prints the binding.
- **A CORE unit is bound by whichever linker the output uses** (`src/main.c`,
  `src/link_api.c`): `--exe` emits it as a second object (`cf_rt_core.o`) for the
  host linker, which is the first place "no archive, no `-l`" is directly
  observable; `--link` compiles it as one more translation unit and lets the
  finalizer resolve the relocations the references already recorded. `-c` cannot
  carry it — one object is one unit — and `--verilog` has no link step, so those
  two report the capability by name at the call site instead of leaving an
  unresolved symbol for a backend to trip over. The rule this protects is in
  `docs/rt-runtime.md`: a capability a hardware kernel can call must be `INLINE`
  or `PORT`.
- `cf_add_symbol()` moved from `src/api.c` to `src/runtime.c`, next to the
  resolver that reads its table, so the compiler binary can bind a CORE
  capability without linking the embeddable API object.
- `tests/rt/test_rt_caps.py` grew four cases: the CORE values against an
  independent Python reference with the binding trace asserted, the refusal on a
  target without a link step, an `--exe` build that links two objects and runs,
  and a `--link` build across two translation units. 18/18 pass.

- **`--rt=embedded|synth`** (`src/main.c`, `src/ir/rt_caps.c`): chooses how a
  capability is provided. `embedded` (the default) links the runtime; `synth`
  compiles the capabilities the catalog carries and uses those. The first
  TypeScript helpers are now in the catalog — string `retain`/`release`, 8 lines
  of `ts_runtime.c` — and `--rt=synth` compiles them into a **100-byte** unit
  that is bound ahead of the program. `make test-ts` holds the A/B: three
  programs must produce identical bytes through both modes.
- **Boxed TypeScript values in the catalog** (`src/ir/rt_caps.c`): six more
  helpers — `__cf_ts_any_empty`, `from_number`, `from_bool`, `expect_number`,
  `expect_bool`, `truthy` — alongside the string reference count, for **eight
  helpers in 720 bytes** of machine code. The unit is compiled without headers,
  so the layouts (`CfTsString`, `CfTsAny`, the tag enum) and the libc prototypes
  live in the group prelude and are a contract with `ts_runtime.h`; `make
  test-ts` holds it by running every example through both modes and requiring
  identical stdout, status and diagnostics, including the typed-boundary message
  and exit code.

- **The TypeScript runtime is catalog text, and the archive is gone**
  (`src/ir/rt_caps.c`, `tools/gen_ts_json_unit.py`, `src/frontend/ts/`): the
  logging helpers and JSON are ported, so all 26 helpers now come from the
  catalog — **17,816 bytes compiled in 4.7 ms**. `libcf_ts_runtime.a`,
  `cf_ts_runtime.inc`, `cf_ts_resolve_runtime()`, `CF_RUNTIME_TS`, `ts_runtime.c`
  and the vendored ryu are deleted. The JIT binds the unit by address, `--exe`
  links it as a second object (`cc program.o cf_rt_core.o`, no archive and no
  `-l`), and `--link` compiles it as one more translation unit. `-c` refuses:
  one object is one unit, and the runtime is a second one. `--rt=embedded` with a
  TypeScript input now says this build has no embedded runtime; C and the
  micro-language frontends are unchanged.
- **JSON is generated from its own source** (`tools/gen_ts_json_unit.py`): the
  322 lines are embedded whole rather than transcribed, with the single edit
  that compiling without a locale requires (`strtod_l` with a `newlocale` C
  locale becomes plain `strtod`). `make test-rt` fails when the generated file
  is stale.
- **The console path cannot name `stdout`** (`tools/gen_ts_core_prelude.py`): on
  Mach-O the symbol is `__stdoutp`, reached through a `<stdio.h>` macro a headerless
  unit does not have. Output goes through `fflush(0)` and fd 1, which also keeps
  a native import's `printf` ordered with `console.log`.
- **The number formatter is shared with the compiler** (`src/frontend/ts/ts_number.h`):
  `ts.c` folds constant string conversions at compile time, so the formatter
  moved into a header the generator embeds; one implementation, two hosts.

- **The TypeScript value protocol** (`src/ir/rt_caps.c`,
  `tools/gen_ts_core_prelude.py`): `box_owned_string`, `any_add` (concatenation
  and numeric, with the undefined→NaN and null→0 rules), strict `any_equal`, and
  `any_get` (object property, `length`, index, the `[object Object]` path). Four
  helpers, **24 in total, 8720 bytes**. The property lookup moved into the
  prelude so `object_set` and `get` share one implementation. Under `--rt=synth`
  a program now routinely mixes the two runtimes — `JSON.parse` from the archive,
  the read on its result from the unit — and the A/B agrees on values and on the
  null-read diagnostic. Four names remain embedded: the two JSON entry points and
  the two logging ones.

- **The TypeScript string side, and a formatter without ryu**
  (`src/ir/rt_caps.c`, `tools/gen_ts_core_prelude.py`): `cf_ts_new_string`,
  `__cf_ts_join_parts`, `any_from_string`, `any_expect_string` and
  `cf_ts_format_number` — twenty helpers, **6976 bytes**. The formatter is the
  interesting one: it used ryu for shortest round-trip digits, which a CORE unit
  cannot link. The ported version raises `%.*e` precision until `strtod` returns
  the same double (at most 17 attempts) and reuses the archive's ECMAScript
  formatting tail, so the digits are still the shortest that round-trip.
  `make test-ts` pins `0.1`, `1/3`, `1.7976931348623157e+308`,
  `123456789012345680000`, `1e+21` and `2.220446049250313e-16` in both modes.
  `CF_RT_CORE_DUMP=<path>` writes the unit the compiler compiled, which is what
  a diagnostic inside it refers to.

- **The TypeScript collection cluster, and a generated prelude**
  (`src/ir/rt_caps.c`, `tools/gen_ts_core_prelude.py`): `any_retain`,
  `string_equal`, `any_array`, `any_object`, `array_push`, `any_release` and
  `object_set` join the catalog — a `--rt=synth` program can now build the data
  `JSON.stringify` walks, with the same FNV lookup table and `array_index` rule
  as the linked runtime. Fifteen helpers, **3312 bytes**.
  The layouts a unit needs are no longer mirrored by hand: the script derives
  them from `ts_runtime.h` and `ts_value.h` into `src/ir/ts_core_prelude.inc`,
  which is committed so every build system sees the same bytes.
  `make test-rt` regenerates and compares it, because one added field would
  otherwise shift every offset the unit uses without failing to compile.

- **Each module group gets a prelude; a failing CORE unit no longer unwinds into
  its caller** (`src/ir/rt_caps.c`, `src/rt_core.c`): every capability's source
  must stand alone, so both TypeScript helpers carried the `CfTsString` typedef
  and the concatenated unit died on a duplicate typedef — and the `cf_die` inside
  that nested compile longjmp'd into a frame whose state had already changed,
  which is a segfault rather than a diagnostic. Group preludes remove the
  duplication, and `compile_unit()` installs its own `setjmp` and restores the
  caller's before reporting. The same crash also hid that `--exe` needed
  `required_libraries` restored after the unit was emitted, or the TypeScript
  archive was not staged at all.
- **`--rt=synth` was JIT-only while the port was partial** (`src/main.c`): a
  static archive defines the same helper symbols, so the host linker reports
  duplicates when a synthesized object is linked next to it. In the JIT the bound
  symbol shadows the resolver and both implementations coexist; `--exe` and
  `--link` said so instead of failing in `ld`. Superseded by the archive's
  removal above, which is what made `--exe` and `--link` carry the unit.

### Fixed

- **`? :` did not apply the integer promotions** (`src/frontend/c/c_synth_expr.inc`,
  C99 6.5.15): the branching form stored the true arm at its own type, so
  `at < n ? table[at] : -1` with a `uint16_t` table returned 65535 instead of
  -1. Found by the TypeScript JSON parser, which is built on that idiom; pinned
  by `tests/programs/51_ternary_integer_promotion.c`.
- **A multi-input hosted link compiled the CORE unit in executable mode**
  (`src/main.c`): the unit has to be a relocatable object on the link line, and
  the multi-input path never initialised the fabric the object writer re-emits
  through.

## [1.3.0] - 2026-12-14

### Added

- **`cfrt_ring_*`: a caller-owned ring buffer capability** (`src/ir/rt_caps.c`):
  `init`, `push`, `pop` and `count` over an array of 32-bit words whose first
  four entries are capacity, write index, read index and occupancy, with the
  data following. The explicit occupancy lets the ring hold exactly `cap` words
  instead of wasting a slot, and keeping the header in the caller's array means
  the capability owns no static state — a kernel that declares the array keeps
  the whole ring in local BRAM. Verified natively for wrap-around, full, empty
  and refill, and in Verilator for a single call per kernel.
- **`--verilog` testbench prints every `printf` argument** (`src/fpga/verilog.c`):
  it emitted a `$display` for the first formatted argument only, so a kernel that
  printed five values produced one `PRINTF` line and a differential could not see
  the rest. Arguments are now collected per call, ordered by slot, and each gets
  its own line — which also showed that the ring's "lost" elements were an
  artifact of the capture, not of the computation.
- **Channel synthesis check and no inferred latches** (`src/fpga/verilog.c`,
  `tests/backends/fpga/test_fifo.py`): every channel output is now driven in the
  combinational default (`we`, `wdata`, `re`), so a state that does not touch the
  channel cannot latch its value — Yosys reported exactly that latch on
  `chan_wdata` before the fix. The test now also synthesizes the design with
  `synth_ice40` and asserts the capacity edges (exactly full, one past it). A
  two-kernel pipeline with one depth-16 channel is 280 LUTs and 2 BRAMs.
- **Native channel is single-producer/single-consumer, lock-free**
  (`src/ir/rt_caps.c`): the channel no longer reuses the ring's shared occupancy
  word, which two threads cannot both write. It uses two monotonic counters that
  each side owns outright, so occupancy is derived (`head - tail`, wrap-safe) and
  the capacity is exact; the address is `counter % depth`. The data write happens
  before the index is published with a release store, and a consumer acquires the
  index before reading the data. `tests/backends/fpga/test_fifo.py` now runs the
  differential over two real pthreads with depth 8, so backpressure is exercised
  (528 x3).
- **Channel push emitted bitwise instead of logical not**: the push result is
  `!full` and was written as `~full`. On a 1-bit wire inside a wide assignment
  that is `0xFFFFFFFE`, which is truthy, so a full channel looked writable, one
  item was dropped per full-channel pass and the consumer waited for it forever.
  The failure only *looked* size-dependent (a depth-16 channel deadlocked above
  46 items, depth 20 was fine) because it needs a push evaluated on a cycle where
  the channel is full. The test now drives 128 items through a depth-16 channel.
- **Generated pipeline top (`--verilog --tb`)** (`src/fpga/verilog.c`): a
  design that uses channels now gets a `cf_top` module — one `cf_fifo_<name>`
  per channel, every participating kernel instantiated, the sides wired, all
  kernels started together — plus a `tb_cf_top` testbench that prints the sum of
  the kernels' return values. Each kernel's `done` is a one-cycle pulse, so the
  top latches completion per kernel and asserts `done` once it has seen all of
  them. Pipeline kernels must take no parameters and use no external memory
  (concurrent machines sharing one memory bus have no defined arbitration), which
  is diagnosed rather than left to race. `tests/backends/fpga/test_fifo.py`
  checks the generated top end to end: 45 natively, 45 in Verilator.
- **`cfrt_fifo_*`: a channel between two FSMDs** (`src/ir/rt_caps.c`,
  `src/fpga/verilog.c`): the first `RT_PORT` capability. Natively a channel is
  the ring implementation over a global array; in RTL a kernel that pushes grows
  `chan_we/chan_wdata/chan_full`, a kernel that pops grows
  `chan_re/chan_rdata/chan_count`, and the top instantiates one `cf_fifo_<name>`
  module. The global array is the declaration — its name names the channel and
  its size (`4 + depth` words) gives the depth. A port capability is never
  inlined, and its call no longer ends a basic block: doing so left the result
  wire "cross-block" and the emitter read its latch from the previous cycle.
  `tests/backends/fpga/test_fifo.py` (`make test-fifo`) wires a producer and a
  consumer to one channel and checks that the drained sum matches natively and
  in Verilator (45 both). Generating the top automatically is the next slice.
- **`cfrt_pool_*`: a caller-owned bump allocator** (`src/ir/rt_caps.c`):
  `init`, `alloc`, `used` and `reset` over an array of 32-bit words whose first
  two entries are the byte capacity and the bytes used. The caller owns the
  arena, so there is a bound the frontend can state and RTL can size; `alloc`
  returns a pointer (four-byte aligned) and `0` on exhaustion, and there is no
  `free` by design — allocate until done, then reset. Verified natively for
  allocation, writes through the returned pointers, exhaustion and reset, and in
  Verilator for a round trip.
- **Synthesized runtime capabilities (`src/ir/rt_caps.c`, `docs/rt-runtime.md`)**:
  a `cfrt_*` call is no longer an extern. After Pass A the C frontend scans the
  token stream, registers each catalogued name as a defined core with the
  catalog's signature, and `cf_rt_cap_emit()` writes the body as netlist nodes.
  The call site becomes an ordinary `OP_CORE_CALL`, so the optimizer,
  register allocator and every backend treat the synthesized runtime like
  hand-written code — and the identical nodes reach the Verilog FSMD emitter,
  with no runtime library, header or link step. Names beginning with `cfrt_`
  are reserved; an unknown one is a compile error naming `--rt-list`. Initial
  catalog: `cfrt_crc32` (incremental, zlib-compatible) and
  `cfrt_sat_add_i16` (branch-free saturating add). `make test-rt` checks the
  arithmetic against an independent reference, determinism of the netlist, the
  error path, and RTL agreement under Verilator.
- **`--verilog`: three shapes that diverged from native are fixed** — a push
  loop through a memory array followed by a drain loop (was 0), the same through
  `cfrt_ring` (was 10), and chained `cfrt_crc32` calls over a variable (was
  112844655). All three were plain C programs first, so the cause was not the
  capabilities. `slot = v; ...; slot` inside one basic block must yield `v`; the
  native emitters execute the two in order, but the Verilog emitter lowers
  `OP_FFLOP_WR` to `next_ff_N` (clocked) and `OP_FFLOP_RD` to the current
  register, so a read in the same state observed the previous value. An inlined
  call produces exactly that shape. `verilog.c` now emits such a read as the
  value being written earlier in the same state; a slot only lives in a Flip-Flop
  when its address is not taken, so no aliasing store can intervene. The rule is
  local to this backend on purpose: the same forwarding in `opt.c` fixed these
  programs but grew a >64 KiB computed-goto method past the JVM splitter's
  budget. Covered by
  `slot_forward_helper_loops`, `slot_forward_ring` and `slot_forward_chained_crc`
  in `tests/backends/fpga/test_fpga_hls.py` (12/12).
- **Bare-metal `printf` and cross-target coverage matrix**: the C frontend
  expands `printf` into a fixed-arity runtime call on 32-bit bare-metal
  targets (which cannot compile variadic definitions),
  `tests/baremetal/mini_libc.c` provides the formatter and the libc subset the
  corpus uses, and `tests/coverage/target_matrix.py` (`make test-coverage`,
  `make test-coverage-run`) reports per target which `tests/programs` compile
  and which execute identically to a native build.
- **FP wires and double homes on the 32-bit targets**: doubles take even/odd
  GPR pairs as Flip-Flops on MIPS32/OpenRISC; FP wires are coloured on ARM32
  (VFP singles and doubles, a double reserving its odd partner) and
  single-precision wires on MIPS32/OpenRISC (shared GPR file, across the
  `mtc1`/`mfc1` boundary on MIPS).
- **Thumb register allocation**: the `--density` emitter colours Flip-Flops
  and wires into `r5`-`r7` (16-bit `PUSH`/`POP` cannot reach higher
  registers) and saves exactly the registers it uses.
- **Constant rematerialisation on PPC32/RV32**: a spilled integer constant is
  rebuilt at each use instead of round-tripping through a frame slot.
- **Floating-point register allocation (ARM32, MIPS32, OpenRISC)**: ARM32
  colours VFP Flip-Flops into `s16`-`s31` (doubles as even `d8`-`d15` pairs,
  saved with `vpush`/`vpop`); MIPS32 and OpenRISC colour single-precision
  Flip-Flops into their shared GPR pool (doubles still spill there).
- **Floating-point register allocation (PPC32, RV32)**: PnR colours FP
  Flip-Flops into the callee-saved FPR file (`f14`-`f31` on PPC32,
  `fs0`/`fs1`/`fs2`-`fs11` on RV32) and the emitters save/restore those
  registers. FP wires are coloured too, except values whose frame slot the
  emitter uses as multi-word scratch.
- **RV32 register allocation**: PnR colours RV32 integer Flip-Flops and wires
  into `s1` and `s2`-`s11` and the emitter saves/restores them above the slots
  (the `s0` frame pointer and incoming-argument layout are unchanged).
  `CF_NO_REGALLOC=1` restores spill-all.
- **PPC32 register allocation**: PnR colours PPC32 integer Flip-Flops and
  wires into `r14`-`r30` and the emitter saves/restores the used registers.
  `CF_NO_REGALLOC=1` restores spill-all.
- **ARM32 register allocation (A32)**: PnR colours ARM32 integer Flip-Flops
  and wires into `r5`-`r8`, `r10` and `r11` (callee-saved; `r9` reserved) and
  the emitter pushes/pops exactly the registers it uses. `CF_NO_REGALLOC=1`
  restores spill-all; the Thumb (`--density`) emitter is still spill-all.
- **MIPS32 register allocation**: PnR colours MIPS32 integer Flip-Flops and
  wires into `$s0`-`$s7` by live interval, and the emitter saves/restores the
  `$s` registers it uses. `CF_NO_REGALLOC=1` restores spill-all.
- **OpenRISC 1000 register allocation**: PnR now colours OpenRISC integer
  Flip-Flops and wires into the callee-saved file `r14`-`r31` by live
  interval (spilling when intervals overlap), and the emitter saves/restores
  the callee-saved registers it uses. `CF_NO_REGALLOC=1` restores the old
  spill-all behaviour. Verified differentially under `qemu-system-or1k`.
- **OpenRISC 1000 backend** (`--arch=or1k`): a spill-all emitter for
  big-endian OpenRISC 1000 (ILP32) covering integer C, 64-bit integers,
  floating point, 32-bit atomics (`l.lwa`/`l.swa`) and ELF32 object output
  (`-c`), plus a bootable bare-metal image for QEMU's `or1k-sim` machine.
  Verified differentially under `qemu-system-or1k`.
- **JVM target (`--jvm`, `--arch=jvm`)**: a classfile backend built on a new
  verified typed stack IR (`src/ir/stack_ir.h`, `stack_lower.c`,
  `stack_verify.c`) and a classfile writer (`src/arch/jvm_classfile.c`).
  Every IP core becomes a `static long f_<name>(long …)` method in one
  `CFProgram` class (classfile v49, so the inference verifier applies and no
  `StackMapTable` is needed). C globals and string literals live in a shadow
  `byte[]` heap initialised from `__cf_init_globals`; little-endian load/store
  helpers, unsigned division/compare and float bit-moves are generated as
  static methods. Integer/FP scalar C, branches, recursion, calls and typed
  memory are supported; `STACK_ADDR`, function pointers, varargs, atomics,
  SIMD and libc calls are rejected with a diagnostic. Measured on OpenJDK 27
  against `javac`: 0.81–1.00× of `javac` time under C2 on `fib`, `sieve`,
  `mandelbrot` and `collatz`, with identical results; 2–4.7× slower under the
  interpreter, which is what the code-shaping milestone targets. See
  [`docs/jvm-target.md`](docs/jvm-target.md), `make test-jvm` and
  `make bench-jvm`.

- **JVM target: M4 — verifier-derived `StackMapTable` and >64 KiB methods.**
  The stack IR verifier now runs a block-level local-state fixpoint over the
  CFG (labels are block starts, conflicting paths join to `top`, loads are
  checked against the join) and publishes deduplicated frame vectors for every
  branch target and every empty-stack point. The classfile moves to v52 and
  carries one `full_frame` per frame point, including the two hand-written
  helpers with internal branches. A method whose body would exceed the 64 KiB
  `code_length` limit is now split instead of rejected: monolithic emission is
  tried first, and if it does not fit the IR is cut at IR labels (and, for a
  block larger than the budget, at operand-stack-depth-0 points). Each part is
  `static int f_<core>_p<k>(long[] sl, double[] sd)`; its prologue restores the
  entry locals, every control transfer stores the exit locals and returns the
  next part index, and the public `f_<core>` is a `tableswitch` dispatcher.
  `CF_JVM_FORCE_SPLIT=<bytes>` forces the splitter on small programs for
  testing, `CF_JVM_FLAT_BOOL=1` selects the branchless comparison form.

  Measured: the M4 bytecode is identical to M3 apart from constant-pool
  indices, and the v52/frames cost is inside noise (0.95–1.05× in a paired
  same-run A/B); the branchless form loses 19% on `sieve` under C2 because its
  comparison feeds a branch, so the javac branch shape stays the default (the
  alternative is 12% faster on `fib` under C1); splitting costs 3–5× when a
  hot loop crosses a part boundary, which is why it remains a size fallback.
  `tests/test_jvm_target.py` re-emits the whole corpus at a 64-byte part budget
  and compiles a generated >64 KiB function through the automatic path; both
  must match the native JIT. The fusion slack in `max_stack` was raised from 6
  to 20 slots after a large return expression overflowed the JVM's stack check.
  See [`docs/jvm-target.md`](docs/jvm-target.md#m4-delta-stackmaptable--splitting).

- **JVM target: M5 — libc shim, stack frames and self tail calls.**
  A C library call is lowered to a sequence of small `ST_INVOKE` primitives:
  `printf` with a constant format is parsed at compile time into literal
  `PrintStream` writes plus integer/hex/string/double specs (the Java format is
  derived from the C one; `%f` goes through an exact `BigDecimal` because
  `Formatter` rounds half-up and C rounds half-even; `Locale.ROOT` keeps the
  C decimal point), and `puts`, `putchar`, `exit`/`abort`,
  `memcpy`/`memmove`/`memset`, `strlen`/`strcmp`, `malloc`/`calloc`/`free`,
  `atoi`/`atol`/`atoll`, `sin`/`cos` and `getenv` are one-call helpers.
  `STACK_ADDR` now works: a core with address-taken locals allocates its
  `local_mem_bytes` from a static bump pointer at entry, restores it before
  every return, and keeps the frame base in an extra local. A self tail call
  becomes a loop that stores the new arguments and jumps back after the
  prologue. The `tests/jvm_diff.py` harness (also `make test-jvm-diff`) runs the
  whole 49-program differential corpus through `java` with
  `CF_JVM_PLAIN_MAIN=1` and diffs stdout + exit code against `clang -O2`:
  0/49 before M5, 39/49 now, with the remaining ten reported by feature.

  The corpus found and this change fixes seven real backend bugs, none of which
  the hand-written corpus had caught: `MUX_TST1` and `MUX_CMP_IMM` had their
  arms swapped (`(n&1)?a:b` computed the opposite branch); `BR_CMP_IMM`
  sign-extended the immediate for unsigned comparisons (`v >= 0xA000u` compared
  against `0xFFFFA000`); an aggregate static initializer at `base+k` was not
  recognised as an array access, half-initialising a direct array; `OP_ARG.aux`
  is a register index so mixed int/FP calls mapped arguments wrongly; a core
  returning `float`/`double` pushed the ABI result as `F64` instead of raw bits;
  and `(unsigned long long)->double` used a rounding-incorrect identity.
  See [`docs/jvm-target.md`](docs/jvm-target.md#m5-delta-libc-frames-tail-calls).

- **JVM target: function pointers.** `CORE_ADDR` is the core id as a long
  (stored, passed, returned, compared, put in a table) and `CALL_IND` stages
  the callee and arguments in scratch slots and `tableswitch`es over the core
  ids, invoking the matching core with its own arity. A new
  `tests/jvm/fnptr.c` covers calls through a variable, a static callback
  table, a callback argument, a ternary-selected pointer and a void callback.
  Two latent bugs surfaced: `CALL_IND` was missing from the value-op set (so
  its result had no temp), and an argument temp was retired at the `ARG` node
  instead of the call that reads it, so a call result passed to `printf` could
  be clobbered by the next argument's evaluation. `qsort` remains unsupported.

- **JVM target: atomic builtins.** The frontend accepts `__atomic_*` and
  `__sync_*` for this target; `ATOMIC_LD`/`ST`/`ADD`/`RMW`/`CAS` lower to plain
  load/store/read-modify-write/compare-and-swap (with a two-cell spill for the
  address and old value), and a fence is a no-op. The target cannot create
  threads, so no other thread can observe a reordering; this is exactly atomic
  for every program it can compile. The differential corpus's atomics program
  now matches `clang -O2`, taking the suite to 40/49.

- **JVM target: variadic definitions.** The frontend accepts `va_start`,
  `va_arg`, `va_copy` and `va_end` for this target. A variadic core is emitted
  with a hidden first `long` parameter: a pointer to an area the caller filled
  with every argument in an 8-byte slot. `va_start` returns a cursor into that
  area past the named parameters; `va_arg` loads the requested width and
  advances one slot; `va_copy` copies the cursor and `va_end` is a no-op. The
  caller evaluates each argument once, packs the area from the stack
  (`ST_VA_AREA`), reloads the named arguments from it rather than evaluating
  them again, and releases the area after the call (`ST_VA_LEAVE`). Indirect
  calls pack one area for the candidate cores that are variadic; a split
  variadic core forwards the hidden pointer through its state arrays. The IR
  slot model is unchanged: the hidden pointer is not an IR local, and a
  monolithic variadic method simply shifts its IR locals two JVM slots up.
  Re-entrancy is structural (the pointer is a per-call argument, not a global),
  and an area is released on return, so a call in a loop does not accumulate
  memory. `tests/jvm/varargs.c` covers the ABI (ints, doubles, promotions,
  `va_copy`, nesting, a function pointer and 5,000 calls in a loop) in both the
  monolithic and force-split modes. The differential corpus's long-double
  program now matches `clang -O2` (long double is f64 here and the program only
  uses exact values), taking the suite to 41/49; program 43 still needs
  `vsnprintf`, which the shim does not provide.

- **JVM target: the rest of the libc surface.** The shim now covers
  `strtol`/`strtoll`/`strtoul`/`strtoull` (whitespace, sign, `0x` and
  leading-`0` prefixes, an end pointer, digits via `Character.digit`),
  `strtod`/`atof` (scans the longest decimal prefix and uses
  `Double.parseDouble`, so ordinary input is correctly rounded), `memchr`,
  `strcspn`/`strspn`/`strpbrk` (nested byte loops, int-only frames) and
  `strncat`/`strcat` (`System.arraycopy` plus a terminator). `snprintf` and
  `sprintf` with a literal format re-use the compile-time printf parser: the
  shim redirects its static `SINK` (`System.out` normally) to a
  `PrintStream` over a fresh `ByteArrayOutputStream`, formats exactly like
  `printf`, then copies `min(n-1, length)` bytes into the caller's buffer,
  terminates it, restores the sink and returns the full length. Nested
  `snprintf` calls in argument position are safe (a call is materialised
  before the outer call starts), and the lowering guards the unreachable
  non-materialised case. `tests/jvm/libc_extra.c` covers the surface in both
  the monolithic and split modes; programs 10 and 24 now match `clang -O2`,
  taking the differential corpus to 43/49.

- **JVM target: computed goto.** `&&label` becomes the label's dense id plus
  one (a non-null `long`), so label addresses can be stored in arrays, passed
  around and compared; `goto *p` pops the id and emits a `tableswitch` over
  every label whose address is taken in the function, each case jumping to
  that label's bytecode offset and an unknown value throwing immediately
  instead of falling into unrelated code. The stack-IR verifier gives
  `ST_JMP_IND` one CFG edge per address-taken label, so the stack-map frames
  and the reachability check come from the same dataflow as static branches;
  a computed-goto core is kept monolithic because its label set cannot travel
  through the splitter's state arrays. A static initializer holding `&&label`
  is diagnosed (the label lives in another core; use a local array).
  `tests/jvm/computed_goto.c` covers forward and backward dispatch, a local
  address table and address identity. Program 36 now matches `clang -O2`,
  taking the corpus to 44/49.

  The stack lowering also grew a netlist reachability pass: code that no path
  reaches (the frontend emits an end-of-then jump even after a `goto`) is
  dropped, because an unreachable instruction has no stack-map frame the JVM
  verifier can justify. That makes `<label>`-only predecessors and general
  dead code after a `goto` compile instead of being rejected.

- **JVM target: `alloca`.** `__builtin_alloca` (and `alloca.h`) is accepted
  for this target. The size is evaluated once; the frame arena is bumped by
  `((size + 15) & ~15) + 16` and the returned address is rounded up to 16, so
  it suits any scalar. A core that calls `alloca` gets the same
  per-activation frame as an address-taken local (even when it has none): the
  prologue marks the arena and every return rolls the bump pointer back, so
  allocations live until the function returns and loops need no bookkeeping.
  The IR value `alloca` produces now gets a temp like a call result, which
  also fixed a temp-reuse collision the first version hit. `tests/jvm/alloca.c`
  covers dynamic arrays, a formatted tag, a loop, alignment and recursion;
  program 44 now matches `clang -O2`, taking the corpus to 45/49.

- **JVM target: `qsort` and `vsnprintf`.** `qsort` is an insertion sort written
  in bytecode over `size`-strided elements; the comparator arrives as a core
  id, and a second helper dispatches it to the matching two-argument core with
  its own call site. The scratch element comes from the frame arena and is
  released before returning. `vsnprintf`/`vsprintf` now parse a *runtime*
  format string: each conversion's C spec is translated to a Java one (length
  modifiers stripped, `i`→`d`), the value is read from the `va_list` cursor,
  and `java.util.Formatter` renders it; `%f` without flags/width uses the
  exact `BigDecimal` path, `%s` builds the string from the heap, `%u` uses
  `Long.toUnsignedString`, and the output is copied into the caller's buffer
  with C's truncation and full-length return. `tests/jvm/qsort.c` and
  `tests/jvm/vsnprintf.c` cover both; programs 13 and 43 now match
  `clang -O2`, taking the corpus to 47/49. Two Java/C formatter differences
  are documented: `%g` keeps trailing zeros, and an integer precision such as
  `%.3d` is stripped because Java's formatter rejects it.

- **SROA: do not partially promote an escaping stack frame.** A frame is one
  object, so a pointer into any part of it can reach every slice. The pass used
  to treat each `STACK_ADDR` offset as a separate object and rejected only
  slices overlapping a tainted base's extent; on targets without bulk-memory
  copies (the JVM) the unrolled struct-array initializer built later elements
  from separate bases, those elements were promoted, and the shadow-heap
  stores vanished, so reading the array through a pointer saw zeros. Any
  tainted stack base now disables promotion for the whole core. A
  brace-initialised local struct array in `tests/jvm/qsort.c` is the
  regression.

- **JVM target: `va_arg` of a struct.** A variadic aggregate argument occupies
  one 8-byte slot holding the address of the caller's object, so
  `va_arg(ap, struct S)` now loads that pointer and copies the object into a
  frame temp instead of diagnosing "va_arg requires a scalar type"; writing
  through the result does not modify the caller's argument. `tests/
  test_jvm_target.py` gains an `ORACLE: clang` header for files whose feature
  the host targets do not implement, and `tests/jvm/va_aggregate.c` covers
  16-, 12- and 16-byte structs (including a leading `double`) and a scalar
  interleaved with aggregates.

- **JVM target: split methods merge basic blocks into regions.** The method
  splitter used to cut at every label, so a 64 KiB-forced method became one
  part per basic block and every loop that crossed a block boundary paid a
  state-array round trip (measured 3.6x on `copy_i64`). Consecutive blocks now
  merge into a single-entry region as long as the region fits the budget and
  every label it absorbs is only entered from inside it (address-taken labels
  always start a part, and a backward edge into a label keeps it a part start).
  `copy_i64` drops from 38 parts to 2 and from 3.6x to 1.1x at a 1000-byte
  budget, `sum_f64` from 58 to 4. Two related fixes: an in-part conditional
  branch used the `-1/0/1` comparison test on the `0/1` flag the comparison
  produces (wrong direction for every condition except `!=` and `>`), and a
  part that ended in a `jmp` to the following instruction emitted no return at
  all. `tests/jvm/region_cond.c` covers every condition code plus a float
  `if/else` inside a loop, and `tests/jvm_diff.py --split=64` now runs the
  whole differential corpus through the splitter.

- **JVM target: malloc/free with a real free list.** The shim's allocator was
  a pure bump pointer: `free` was a no-op, so any long-running loop leaked the
  fixed 8 MiB region.  Blocks now carry an 8-byte boundary tag (size with a
  free bit), allocation is first fit over an address-ordered free list with
  splitting, and `free` reinserts the block and coalesces with its physical
  neighbours.  `tests/jvm/malloc_reuse.c` runs 20k alloc/free cycles, checks
  that live blocks survive the reuse of their neighbours, and that freeing
  everything coalesces into one 100 KiB block.

- **SROA: scope a leaked stack address to its object.** The conservative fix
  above disabled promotion for the whole core when any stack base escaped.
  The C frontend now records every local object's extent in the frame
  (`CfLocalObject`, one pool per translation unit), so an escaping pointer
  taints only the object it points into: independent locals keep their
  promoted flip-flops, and every element of the escaping object (including
  the separately-based stores of an unrolled struct initializer) stays in
  memory.  Cores without extents (other frontends, `va_list` storage, scopes
  whose extents overlap ambiguously) keep the whole-frame rule.
  `tests/core/test_sroa_objects.py` checks both directions.

- **JVM target: scalar vectorised C and framed split methods.** Every frontend
  vectorisation entry point now excludes the JVM target (the min/max and
  shifted-max templates were missing the gate and emitted `V*` ops the backend
  does not lower), so vectorised C compiles as its scalar loop — program 39
  joins the corpus. A framed split method now allocates its heap frame in the
  public dispatcher and carries the base through the state arrays (the
  verifier already marks that slot as a `long`), releasing it when the part
  loop finishes; this exposed a splitter bug where the final mid-block segment
  start was never recorded, so a single-block method could report "1 part" and
  still overflow 64 KiB. Program 38 (a self-hosting compiler) now matches
  `clang -O2` in 230-odd parts, and the generated >64 KiB test gained a framed
  variant. The differential corpus is **49/49**.
- **JVM target code shaping**: single-use expression trees in the same basic
  block are fused into their user instead of being stored to a local and
  reloaded, only materialized values get a local, and those slots are recycled
  per basic block from per-JVM-type free lists (a slot never changes type).
  Block-local temps skip the zero-init that flip-flop slots and cross-block
  values still need. Shift-by-constant became its own stack-IR op, dropping
  the `ldc2_w`+`l2i` narrowing from every sign/zero extension. Generated IR
  shrank 19–31 % and `-Xint` time dropped 11.6 % (fib), 13.9 % (sieve),
  17.1 % (mandelbrot) and 26.8 % (collatz); C1 and C2 are unchanged, as the
  mode split predicted. `CF_JVM_NO_FUSE=1` restores the pre-M2 shape for A/B
  runs and `--stats` now reports `methods/ir/locals/fused`.
- **JVM target memory fast path (M3)**: a whole-program provenance analysis
  classifies 1-D scalar globals whose address never escapes and whose every
  access has the same width and element scale as *direct arrays*. They are
  emitted as `private static final` Java primitive arrays (`int[]`, `double[]`,
  …) and every element access becomes a single `?aload`/`?astore`, so the
  interpreter executes one opcode where it used to call a helper that
  assembled the value from bytes. Everything else keeps the shadow heap.
  `CF_JVM_BYTE_HEAP=1` restores the pre-M3 memory model for A/B and
  `CF_JVM_BYTEBUF_HEAP=1` selects `java.nio.ByteBuffer` heap accessors (a
  documented trade-off: 58 % faster under C2 on a heap-bound kernel, 4.5×
  slower in the interpreter, which is why typed arrays are the default).
  Measured against the pre-M3 memory model: `scale_i32` −70.8 % interpreter /
  −43.9 % C2, `sum_f64` −87.2 % / −31.7 %, `copy_i64` −89.9 % / −71.7 %;
  8-bit kernels (`sieve`, `mandelbrot`) unchanged, as a `baload` was already
  one opcode (`sieve` also falls back: its inner loop uses a strength-reduced
  address with two dynamic terms). The element index is recovered through
  `COPY`/`ADD`/`SUB`/flip-flop propagation, accepting a folded index only for
  byte arrays or an explicit `<< log2(size)`; anything else disqualifies the
  global, so mixed programs stay correct. `tests/jvm/memory_mixed.c` covers the direct, same-width-view,
  address-taken and cross-width cases, and `--jvm` now rejects `--link`, `-c`,
  `--exe`, `--bare-metal` and `--verilog` with a clear diagnostic.

- **Induction-variable strength reduction in LICM** (`src/ir/opt_licm.inc`).
  For a unit-step induction variable `iv` and a loop-invariant `k`, the
  multiply `t = k * iv` becomes an additive induction variable: `t` is
  initialized to `k * iv_entry` in the preheader and advanced by `k` right
  after each `iv = iv + 1`, so `t == k * iv` holds at every point of the loop
  (uses that escape the loop are rejected). On the FFT benchmark this turns
  `mul w9, w20, w19` into `add w9, w9, w20` and cuts the median run from
  0.74 ms to 0.71 ms (ratio vs Clang -O3 1.11x -> 1.06x); focused A/B runs on
  Sudoku DLX, 3-Body and World3 showed no regression, and the 19-kernel
  corpus geomean stayed at 0.883-0.884x vs 0.880x baseline (within run noise).

- **MIPS32 backend** (`--arch=mips32`): a spill-all emitter for big-endian
  MIPS32r2 (O32 ABI) covering integer C, 64-bit integers, floating point,
  32-bit atomics (`ll`/`sc`) and ELF32 object output (`-c`), plus a bootable
  bare-metal image for QEMU's `malta` machine. Verified differentially under
  `qemu-system-mips` and linked with `ld.lld -m elf32btsmip`.

### Experiments

- **Loop-invariant constant hoisting into a Flip-Flop slot
  (`src/ir/opt_licm.inc`, gated by `CF_CONST_HOIST`), measured and reverted.**
  Materializing an in-loop `OP_CONST` once in the preheader and reading the
  pinned slot inside the loop removed two literal-pool loads from the FFT
  inner loop (21 -> 19 instructions), but FFT run time did not improve
  (0.74 -> 0.74 ms, ratio 1.10x-1.11x unchanged, the loop is dominated by the
  `sincos` call), while Merge Sort regressed consistently (4.18 -> 4.72 ms,
  ratio 1.07x -> 1.17x) from the extra live register. Correctness held
  (40/40 native tests with the gate on), but with no win and a real
  regression the code was removed.

### Fixed

- **`--verilog` testbench memory aliased sub-word data** (`src/fpga/verilog.c`):
  a kernel that mentions a global or a string gets the external memory port, and
  the generated testbench modelled that memory as 1024 64-bit words addressed by
  `mem_addr[12:3]`. Two 32-bit elements at byte offsets 0 and 4 therefore hit the
  same word, so any u32 or u8 array in such a kernel simulated incorrectly while
  being correct natively — which made the first ring tests look like a state
  scheduler bug. Memory is now byte-addressed, modules publish `mem_size`
  (8/16/32/64) on every store so the testbench writes exactly the addressed
  bytes, reads are assembled from an eight-byte little-endian window, and the
  data arena is preloaded byte by byte.
- **`--verilog` narrow stores into local BRAM** (`src/fpga/verilog.c`): a value
  narrower than the cell was sliced as `w38[31:0]` on an 8-bit wire, which
  Verilator rejects. `emit_verilog_wire_bits()` widens or narrows a wire to an
  exact width before it enters a concatenation.
- **`--verilog`: signed immediates in `OP_MUX_CMP_IMM`** (`src/fpga/verilog.c`):
  the emitter printed two width prefixes on one literal (`64'sd64'd100`), which
  is not valid Verilog, so any kernel whose control flow was if-converted into a
  signed compare-against-immediate — a clamp, a saturating add, a branchless
  wrap-around — could not be simulated at all. Now emits a single correct
  prefix; `tests/backends/fpga/test_fpga_hls.py` gains a `clamp_signed_imm`
  kernel.
- **`long` is still 16-bit at run time on the PDP-11** (and on the Z80, 6502
  and 8086): the type system says four bytes and storage/layout follow that,
  but the IR carries values in 16-bit wires, so arithmetic above 65535 is not
  computed correctly. Fixing it needs the wide-integer lowering to work with
  16-bit limbs; the PDP-11 backend itself has all the pieces (`ADC`/`SBC`
  chains, `MUL`'s 32-bit product, `ASHC`).

- **Signed division by a constant on 16-bit targets**: the Granlund-Montgomery
  strength reduction picked the 64-bit magic unless the target was ILP32, so
  `x / 100` on the 8086 and PDP-11 divided by a 64-bit magic through a 16-bit
  high-multiply and returned the wrong quotient (e.g. 2121 / 100 == 20). The
  magic width now follows the target word size (16/32/64), and the divisor is
  bounded to the target's signed range. Covered by a `div_const` case in
  `tests/backends/8086/test_8086_emu.py` and `tests/backends/pdp11/test_pdp11_emu.py`.

### Changed

- **V frontend build time**: builtin declaration lookup now caches the
  `vlib/builtin` file list and source text and memoizes searches, the
  independent C header-bridge units compile concurrently, and vlib C link
  sources are compiled in the background during code generation and
  substituted as objects at link time. Building VTK Calc on macOS ARM64 fell
  from 6.73 s to 0.87 s (median of 10), 3.13× faster than reference V 0.5.3 in
  the same session. See [`docs/performance.md` §6.7](docs/performance.md#67-v-frontend-vtk-calc).

### Added

- **PowerPC 32-bit target (`--arch=ppc32`)**
  (`src/arch/bitstream_ppc32.c`, `src/arch/bm_ppc32.c`, `tests/ppc32/probe.c`,
  `tests/test_ppc32_qemu.py`, `docs/ppc32-target.md`). Compiles C to
  big-endian PowerPC machine code with a spill-all emitter, as a bootable
  bare-metal ELF32 (`EM_PPC`) image for QEMU's `bamboo` (PPC440EP) machine:
  NS16550A UART console at `0xef600300`, a boot stub at `0x01000000`,
  `r3`-`r10` argument registers (even-aligned pairs for 64-bit integers) and
  `r31` as the frame pointer. 64-bit integers use the frontend's limb
  lowering. A 44-line probe covering the integer subset, 64-bit integers,
  switch tables, struct copies, `alloca` and bit intrinsics is executed under
  `qemu-system-ppc` and compared byte for byte with the host compiler's
  output. Floating point, object output, atomics and the in-process JIT are
  not implemented yet.

- **RISC-V 32-bit target (`--arch=rv32`)**
  (`src/arch/bitstream_rv32.c`, `src/arch/bm_rv32.c`, `tests/rv32/probe.c`,
  `tests/test_rv32_qemu.py`, `docs/rv32-target.md`). Compiles C to RV32IMAFD
  (ILP32D) machine code with a spill-all emitter, as a bootable bare-metal
  ELF32 (`EM_RISCV`) image for QEMU's RISC-V `virt` machine: NS16550A UART
  console, a 256-byte M-mode boot stub at `0x80000000`, `a0`-`a7`/`fa0`-`fa7`
  argument registers with even-aligned pairs for 64-bit integers, and
  `s0` as the frame pointer. 64-bit integers reuse the frontend's
  limb-by-limb lowering for 32-bit targets. A 72-line probe covering the
  integer subset, 64-bit integers, switch tables, struct copies, `alloca`,
  bit intrinsics and f32/f64 arithmetic/conversions/comparisons is executed
  under `qemu-system-riscv32` and compared byte-for-byte with the host
  compiler's output; `--density` adds RVC compressed instructions (-12.5% on
  the probe). `-c` emits an ELF32 `EM_RISCV` relocatable object
  (`src/arch/elf32_riscv.c`) with RELA relocations (`R_RISCV_HI20`/`LO12_I`,
  `R_RISCV_JAL`, `R_RISCV_32`); a probe object is linked with
  `riscv64-elf-ld` against a startup stub and run under QEMU. Atomics and the
  in-process JIT are not implemented yet.

- **ARM 32-bit target (`--arch=arm32`)**
  (`src/arch/bitstream_arm32.c`, `src/arch/arm32_enc.c`, `src/arch/bm_arm32.c`,
  `tests/arm32/probe.c`, `tests/test_arm32_enc.py`, `tests/test_arm32_qemu.py`,
  `docs/arm32-target.md`). Compiles the integer C subset to A32 (ARM-mode)
  machine code for ARMv7-A using the AAPCS32 calling convention, as a bootable
  ELF32 (`EM_ARM`) image for QEMU's ARM `virt` machine: PL011 UART console,
  8-byte-aligned stack at every public interface, register arguments `r0`-`r3`
  with the rest on the stack, hardware `SDIV`/`UDIV` on divide-capable cores,
  `MOVW`/`MOVT` for 32-bit constants, and position-independent inline literals
  for string/global/core addresses. Floating point is VFPv3-D16 (f32/f64
  arithmetic, conversions, comparisons; FP arguments in `s0`-`s15` and results
  in `s0`/`d0`), with the startup stub enabling CPACR/FPEXC. The A32 encoders
  (including VFP) are diff-tested against clang's ARM assembler (74/74) and a
  72-line probe is executed under `qemu-system-arm` and compared
  byte-for-byte with the host compiler's output, covering 64-bit integers,
  dense switch tables, bulk struct copies, `__builtin_alloca`,
  `popcount`/`clz`/`ctz`, and f32/f64 arithmetic, conversions and comparisons.
  NEON/SIMD, variadic FP arguments, atomics, inline asm and the in-process
  A32 JIT are not implemented yet, and all locals are spilled to frame slots
  like the 68000/PDP-11 backends. `-c` emits an ELF32 `EM_ARM` relocatable
  object (`src/arch/elf32_arm.c`) with `R_ARM_ABS32` and `R_ARM_CALL`
  relocations, and the in-tree linker has an ARM target applier; a probe
  object is linked with `ld.lld` against a startup stub and run under QEMU.
  `src/arch/arm32_thumb_enc.[ch]` and `src/arch/bitstream_arm32_thumb.c` add a
  Thumb-2 (T32) emitter selected by `--density`: the whole image is Thumb
  (entry `0x40010001`, Thumb startup stub, `bx`/`blx` addresses tagged with
  bit 0), covering the integer subset including 64-bit integers; floating
  point is rejected in Thumb mode for now. The T32 encoders are diff-tested
  against clang's Thumb assembler (82/82) and the emitter against the same
  host-reference probe as A32. Density is modest so far (the kernel example
  is 3.5% smaller; the wide-integer-heavy probe is larger) pending more
  aggressive 16-bit selection.

- **Digital PDP-11 target (`--arch=pdp11`)**
  (`src/arch/bitstream_pdp11.c`, `src/arch/pdp11_enc.c`, `src/arch/bm_pdp11.c`,
  `tests/backends/pdp11/pdp11_run.c`, `tests/backends/pdp11/test_pdp11_emu.py`, `docs/pdp11-target.md`).
  Compiles the 16-bit integer C subset to PDP-11 machine code as a flat image
  loaded at `01000`, with a 7-word startup stub and DL11 console I/O at
  `177560h`-`177566h`, so images run on hardware, under SIMH, and in the
  in-tree interpreter. The operand model is the eight PDP-11 addressing modes,
  so most IR operations become one instruction with a memory source; EIS
  (`MUL`/`DIV`/`ASH`/`ASHC`/`XOR`/`SOB`) is used, signed division/remainder
  call a small emitted helper because hardware `DIV` is unsigned, and booleans
  materialize after the branch because PDP-11 `MOV` sets `N`/`Z`, and `RTS`
  restores its link register from the stack. `-o *.lda` writes a DEC
  absolute-loader image that SIMH's `load` reads directly, and the startup
  stub waits for the console transmitter to drain before `HALT`. New opt-in
  The emitter takes the ISA's cheap encodings unconditionally: `MOV @slot,R0`
  for a plain pointer dereference, `TST slot` before a branch, `CLR` for a
  zero constant, `INC`/`DEC` for +/-1, which cuts 3.5-3.7% off representative
  images. `.sav` output is an RT-11 memory image whose stub returns through `EMT 350`
  and whose console I/O uses `EMT 340`/`341`, the monitor's `.TTYIN`/
  `.TTYOUT`. New opt-in `make test-pdp11` (60/60 encoder vectors, 35 programs
  at `-O2` and `-O0`, the same 35 as RT-11 images with EMT calls, and the same
  35 on SIMH's independent `pdp11`, which caught the `MOV`, `CMP` and `RTS`
  semantics during development). `make pdp11-mandelbrot` renders the set on a
  VT52-class terminal in 6.6 fixed point.

- **SQLite 3.55 amalgamation builds unmodified**
  (`tests/integration/sqlite/test_sqlite.py`, `tests/integration/sqlite/smoke.c`, `docs/sqlite.md`). The
  9.8 MB single-file `sqlite3.c` (276,609 lines, 3,390 macros) now compiles to
  a hosted Mach-O object on macOS ARM64 with `--grow-buffers` and two VFS
  defines, links against the system libc, and passes a differential smoke test
  (in-memory + file-backed database, prepared statements, transactions, blobs,
  `integrity_check`) with output identical to a clang build. The upstream
  `shell.c` CLI also compiles with CFabric and matches a clang-built shell in a
  scripted session (`.schema`, `.dump`, `.backup`, `.open`, integrity check).
  New opt-in `make test-sqlite`. The amalgamation also exposed missing
  virtual-header declarations that are now provided: `fchown`, `symlink`,
  `gethostname`, host-width `dev_t`/`ino_t`/`nlink_t`,
  `EBUSY`/`ENOLCK`/`ENOTSUP`/`EOPNOTSUPP`/`ENXIO`/`EOVERFLOW`,
  `struct flock` + `F_GETLK`/`F_SETLK`/`F_SETLKW`/`F_RDLCK`/`F_WRLCK`/`F_UNLCK`,
  `utimes`/`futimes`, `struct rusage`/`getrusage`/`RUSAGE_*`,
  `FILENAME_MAX`, `nanosleep`, Darwin's `__uint32_t`, and a Darwin
  `<sys/mount.h>` (`struct statfs`, `statfs`, `fstatfs`, `MNT_*`).

- **Intel 8086 / MS-DOS real-mode target (`--arch=8086`)** (`src/arch/i8086_enc.c`,
  `src/arch/bitstream_8086.c`, `src/arch/bm_8086.c`). Emits flat `.COM` images
  loaded at `0100h` with `CS = DS = ES = SS`, and small-model MZ `.EXE` images with
  separate code and data/stack segments, a startup stub, 16-bit frames and pointers,
  and `INT 21h` console calls (`putchar`, `getchar`, `exit`). Runs in
  DOSBox/DOSBox-X/FreeDOS; tested by a real-mode QEMU boot shim
  (`tests/backends/8086/test_8086_emu.py`, `make test-8086-emu`) and under DOSBox
  (`tests/backends/8086/test_8086_dosbox.py`, `make test-8086-dosbox`). See
  [`docs/dos-8086-target.md`](docs/dos-8086-target.md).

- **Universal static linker (`--linker=cfabric`)** (`src/link/`). CFabric can
  now link ELF32/ELF64 objects and `ar` archives itself instead of invoking the
  system linker, with one target-independent core and per-target relocation
  appliers (IA-32, AArch64, RISC-V 64). It writes static ELF executables, so it
  replaces `ld` for Multiboot kernels and bare-metal images and works when
  cross-linking. `--linker=system` (the default) keeps the old behaviour.
  Archive members are pulled lazily like `ld`, and `--defsym=NAME=VALUE` plus
  `--keep-section=NAME` cover the common linker-script needs. BeOS Lite's
  kernel links and boots entirely through CFabric this way.
  Covered by `tests/linker/test_linker.py`; see [`docs/linker.md`](docs/linker.md).

- **IA-32 struct-by-value ABI** (`src/frontend/c/c_synth.c`,
  `src/arch/bitstream_x86.c`). Struct arguments now follow cdecl: the caller
  pushes the struct's bytes on the stack and the callee receives the address of
  those bytes, so CFabric and GCC/libgcc agree in both directions (previously
  CFabric passed the address as a single word, which only worked between two
  CFabric-compiled functions). Covered by `tests/linker/test_struct_abi.py` for all
  four CFabric/GCC caller/callee combinations.

- **x86-64 `long double` (x87 80-bit)**
  (`src/ir/cfabric_ir.h`, `src/frontend/c/c_synth.c`,
  `src/arch/bitstream_x64.c`). On x86-64 SysV, `long double` is now the
  native x87 extended type in a 16-byte object (`LDBL_MANT_DIG == 64`)
  instead of an alias for `double`. Arithmetic, comparisons, truth tests and
  conversions to/from `float`, `double`, `int64_t` and `uint64_t` are lowered
  to x87 instructions via the new `OP_X87`; `isnan`/`isinf`/`isfinite`/
  `signbit` read the 80-bit layout. The SysV memory-class ABI passes
  arguments in the stack argument area (16-byte aligned) and returns in
  `st(0)`, and variadic definitions read it from `overflow_arg_area`.
  `<float.h>` now reports the x87 `LDBL_*` limits and
  `__SIZEOF_LONG_DOUBLE__` is 16. Covered by
  `tests/programs/45_long_double.c` and the native interop test in
  `tests/integration/test_tooling.py`.
- **x86-64 ELF object TLS** (`src/arch/object.c`, `src/arch/bitstream_x64.c`).
  `_Thread_local` definitions now emit `.tdata`/`.tbss` sections with
  `STT_TLS` symbols, and accesses use initial-exec relocations
  (`@gottpoff` plus `%fs:0`) for both defined and imported TLS. This makes
  thread-local storage work in `-c` objects, `--exe` executables and
  `-shared`/`-fPIC` libraries, isolated per thread. Covered by
  `test_x64_object_tls` in `tests/integration/test_tooling.py`.
- **x86-64 JIT per-thread TLS** (`src/runtime.c`,
  `src/arch/bitstream_x64.c`). Defined `_Thread_local` globals now live in a
  private per-thread block in JIT mode (one block per compilation unit,
  allocated lazily on first access and registered with a pthread key) instead
  of the shared data arena, so threads and units no longer share thread-local
  state. Covered by the pthread isolation check in `test_x64_tls` and the
  multi-unit check in `tests/integration/test_libcfabric.py`.
- **x86-64 object-IR batching** (`src/arch/bitstream_x64.c`,
  `src/ir/codegen.c`). Setting `CF_OBJECT_JOBS` now batches hosted x86-64
  object compiles: each function batch is optimized, allocated and emitted
  before the next is loaded, so a translation unit can exceed the 16-bit
  `MAX_NODES` wire space. The emitter is split into start/batch/finish, and
  text sections are written in final code order because batches follow body
  order rather than core-id order. `test_pipelined_object` now covers
  x86-64.
- **`--overflow-checks`: runtime signed-integer overflow traps
  (`src/frontend/c/c_synth.c`, `src/arch/bitstream_wasm.c`)**. Signed `int` and
  `long long` `+`, `-`, `*`, `/`, `%`, unary `-`, `++`/`--` and compound
  assignment now check their result and trap via `OP_BREAKPOINT`
  (`int3`/`brk`/`ebreak`, `unreachable` on wasm) instead of silently wrapping.
  The 32-bit check is `SXTW(r) != r`; 64-bit add/sub use the sign-bit test,
  64-bit multiply compares `SMULH` with the sign extension of the low half, and
  `-INT_MIN` compares against the minimum. `INT_MIN / -1` and `INT_MIN % -1`
  are guarded *before* the division (x86-64 `idiv` faults on them), and the
  same flag also traps division/remainder by zero and shift counts that are
  negative or at least the operand width (undefined for signed and unsigned
  alike; ARM64's `sdiv`/`udiv` return 0 instead of faulting). On hosted targets
  the trap first writes `cfabric: <reason> in <func> at line <n>` to fd 2 via
  an `OP_EXTERN_CALL` to `write`, so bare-metal and Verilog output stay
  runtime-free. Unsigned arithmetic is never checked (wrapping is defined),
  the SIMD reduction templates are skipped under the flag (they emit their own
  arithmetic), and the default semantics are unchanged when the flag is off.
  Verified by a 1704-case boundary sweep (`INT_MIN/INT_MAX` and
  `LLONG_MIN/LLONG_MAX` pairs for add/sub/mul/div/mod/neg) and by
  `tests/core/test_correctness_fixes.py`.

- **`--timing`: static timing analysis (`src/ir/timing.c`)**. Two relaxations
  over the flat netlist between sequential boundaries report, per IP core, the
  setup critical path (`Long`, max arrival) and a hold proxy (`Short`, min
  arrival seeded only at Flip-Flop reads; `0` is a direct flop-to-flop copy),
  plus an `Fmax` estimate from `--timing=<ns>` (default `1.0` ns per latency
  unit) and the op chain on the critical path. Latencies reuse
  `cf_op_latency()` with Flip-Flop pins, constants, address materialization and
  control pins at zero and `+8` for spills. `--netlist --timing` annotates each
  wire with `long=` / `short=`. An `Attrib` column attributes every unit on the
  critical path to an op family (`fpdiv`/`div`/`call`/`mem`/`mul`/`alu`/`spill`,
  summing to `Long`), so a deep path names its cause instead of just its depth;
  `Work` (total latency) and `ILP` (`Work / Long`, ~1 = latency-bound, high =
  throughput-bound) complete the structural picture, and `Hot` (with
  `--heatmap`) reports the deepest hot path (heat within two orders of the
  core's peak) so a long cold path is not mistaken for a hot one.
  `tools/gap_diff.py` parses the table and adds a
  `CRITPATH(hot=…,top=<family>)` root-cause tag (and a `timing` JSON field) to
  hotspots whose hot path is at least `CRITPATH_MIN` units deep, so a long
  cold path is not prioritized. Covered by
  `tests/core/test_timing.py` and a `timing-arm64` golden mode. The model is
  relative (no clock skew or gate delays), not timing signoff.

- **Integer constant rematerialization (`src/ir/pnr.c`,
  `src/arch/bitstream_arm64.c`)**. A spilled integer `CONST` is no longer
  stored to and reloaded from a frame slot: the value is re-materialized at
  each use as a `mov` immediate. This is always safe because a constant has no
  liveness, and it removes 12 constant spills across the corpus (`sudoku_dlx`
  shrinks by 64 B). `CF_NO_REMAT=1` still disables rematerialization.

- **Combined byte-scan vectorisation (`V9` in `src/frontend/c/c_synth.c`)**.
  `s += a[i]; hits += (a[i] == K);` over a `u8` array now shares one loaded
  vector: the sum widens with `OP_VPADAL`, and the hit count masks the bytes
  (xor with the splatted key, compare-to-zero) and widens that with `OP_VPADAL`
  too, recovering the count with an exact `/255`.  On a 2 GB scan: **2.17 s ->
  0.25 s**, against Clang `-O3`'s 0.45 s (best of 3); the 0..200-length
  remainder path is verified element-for-element against Clang.

- **Byte-sum SIMD widening (`OP_VPADAL`, `src/frontend/c/c_synth.c`,
  `src/arch/bitstream_arm64.c`)**. `u8` reductions were excluded from the SIMD
  matcher because byte-lane `VADD` wraps, so they fell to the 32-byte SWAR
  template. A fused widening accumulate adds four consecutive source bytes into
  each 32-bit accumulator lane (`uaddlp` + `uadalp` on ARM64), so a byte lane
  cannot overflow, and a `u8` sum with an `int`/`unsigned`/`long` accumulator now
  vectorises on ARM64. On a 2 GB byte-sum kernel: **2.16 s -> 0.10 s** (21x),
  from ~43x Clang `-O3` down to ~2x, identical checksum. x86-64 keeps the SWAR
  path (no register outside its allocator pools for scratch). "Byte Sum N=1M" is
  now a `bench/benchmark_vs_clang.py` kernel.

- **Multiple-include fast path (`src/frontend/c/c_lexer.c`)**. A header whose
  first directive is a classic `#ifndef X` / `#define X` guard (or
  `#pragma once`) is recorded in the include cache, and a repeat include is
  skipped without reading or preprocessing it once the guard is defined. The
  guard is accepted only when it wraps the whole file (balanced, no
  `#else`/`#elif` at its level, only comments after `#endif`) and the record is
  revalidated against `(mtime, size)`. Skipping keeps diagnostics exact because
  the line map is a delta between source and pp lines, both of which advance by
  one for the directive.

- **Bulk string-literal capture, literal dedup and `strlen` folding**
  (`src/frontend/c/c_lexer.c`, `src/frontend/c/c_synth.c`). Ordinary literal
  runs are copied with one `cf_store_literal` per `strcspn` run instead of one
  per byte; identical literals share one `str_pool` slot (and one runtime
  address); `strlen("literal")` folds to its length when the name resolves to a
  declared extern and no user core shadows it.

- **Small `OP_MEM_BLOCK` unrolling
  (`src/arch/bitstream_{arm64,x64,rv64}.c`)**. Blocks of at most 64 bytes are
  unrolled with immediate offsets (ARM64 `ldp`/`stp`, x86-64 8-byte moves, RV64
  `ld`/`sd`) instead of paying for loop setup.

### Fixed

- **`&local` hidden behind a macro (`src/frontend/c/c_synth.c`)**. The
  address-taken prescan only accepted `&ident`, so SQLite's
  `getVarint32(&aKey[idx], serial_type)` -> `(u32 *)&(serial_type)` expansion
  was invisible to it; the local stayed a Flip-Flop and synthesis rejected the
  address-of with "cannot take address of non-memory expression". The prescan
  now also accepts `&(x)` and `&((x))` (exactly the parenthesized identifier,
  not `&(a+b)`), so the local is stack-allocated from the start. Covered by
  `tests/programs/48_macro_address_of_local.c`.

- **Parenthesized array declarators (`src/frontend/c/c_decl.c`,
  `src/frontend/c/c_synth.c`)**. A declaration such as
  `static const char *(azHelp[])` (used by the SQLite shell) failed with
  "expected ')' after declarator name": the declarator parser stopped at the
  `[` inside the grouping parentheses.  The array suffix is now applied to the
  type before the closing `)`.  Covered by
  `tests/programs/49_parenthesized_array_declarator.c`.

- **RV64 `OP_MEM_BLOCK` copied 8 of every 16 bytes
  (`src/arch/bitstream_rv64.c`)**. The 16-byte loop emitted one 8-byte
  load/store pair per iteration while advancing the cursor by 16 and counting
  `size >> 4` iterations, so a block larger than 64 bytes copied only half its
  bytes. It now emits both halves; `tests/backends/rv64/rv64_bodies.h` gains a 128-byte
  aggregate-copy kernel (RV64 differential suite 25/25).

- **`VEC_I8x16` `VADD`/`VSUB` encodings (`src/arch/bitstream_{arm64,x64}.c`)**.
  ARM64 fell through to `fadd.2d`/`fsub.2d` and x86-64 to `addpd`/`subpd` for
  byte lanes; both now emit `add/sub.16b` and `paddb/psubb`.

- **`CF_INLINE_DEBUG=1` inliner trace (`src/ir/opt.c`)**. Prints, for every
  inlining query, the caller and callee, the callee's live node count, loop
  count, callsite count, callsite heat and whether it has calls, followed by
  the decision. This is what answered "why is `dlx_uncover` not inlined into
  `dlx_search`": it is, at every hot site (`heat=100`); the remaining calls are
  cold-site copies, so inlining is not the DLX gap.

### Experiments

- **Induction-variable strength reduction (`src/ir/opt.c` Pass 4b2, gated by
  `CF_IV_SR`).** A `MUL(iv, invariant)` inside a loop with a unit-step
  induction variable is rewritten to an additive induction variable
  (`t = k*iv` maintained as `t += k`), which is what Clang does to FFT's
  `k*n`. FFT improves from 1.10x to **1.06x** vs Clang (0.71 ms vs 0.67 ms,
  identical checksum) and native tests stay 40/40. However the full 19-kernel
  matrix measured **0.891x** geomean against **0.881x** without it - within
  per-kernel noise but not a proven corpus win - so it is left behind the
  `CF_IV_SR` gate rather than enabled by default. A companion
  `CF_CONST_HOIST` hoists loop-invariant `OP_CONST` values into a Flip-Flop
  slot (materialised once in the preheader instead of reloaded per use); on FFT
  it adds ~0.5% on top of IV strength reduction (0.714 vs 0.718 ms median) and
  is likewise gated.

- **Runtime-trip 2x loop unrolling (`src/frontend/c/c_synth.c`, gated by
  `CF_UNROLL_RT`), measured and reverted.** A "Case D" in the `for` lowering
  duplicated any call-free body whose condition is a pure loop-invariant
  comparison (`i < n`, `i != n`), with an exact remainder exit between the two
  copies, per-copy `break`/`continue` labels and a one-level depth cap. It was
  aimed at the Sudoku DLX gap: on `propagate_grid` it took the netlist from
  **379 to 554 nodes, exactly matching `clang -O3`'s 554**. But DLX only moved
  ~1.5% (median 6.99 -> 6.88 ms, inside the ±5% run noise), 3-Body was neutral,
  and code size doubled - so the loop overhead it removes is not what
  separates CFabric from Clang there. Correctness held (40/40 native tests with
  the gate on), but with no corpus win the code was reverted.

### Changed

- **Boolean branch sinking and compare-and-branch fusion (`src/ir/opt.c`)**.
  An inlined predicate leaves `if (pred())` testing a MUX tree of comparisons,
  so the value is materialised as 0/1 and then compared against zero. When one
  MUX arm is the constant that decides the branch, the branch is split into two
  branches on the selector and the other arm; each leaf comparison then fuses
  into `BR_CMP` / `BR_CMP_IMM` / `BR_FCMP`, exactly as the same expression
  written directly in an `if` would be. Slot values written earlier in the same
  basic block are forwarded into the branch, and `(x != 0)` / `(x == 0)`
  normalisation is stripped (inverting the branch for the latter).

- **Read-only by-value aggregate parameter demotion
  (`src/frontend/c/c_synth.c`)**. The prologue copies every struct parameter
  into the callee's frame. When the body never writes that copy, never lets its
  address escape, and makes no call or store that could observe the caller's
  object, reads are redirected to the caller's object and the copy stores are
  dropped. `pixel_draw()`'s clip test is the Punity hot path.

- **Sub-width store-to-load forwarding and stack-base canonicalisation
  (`src/ir/opt.c`)**. Load-CSE matches re-materialised `OP_STACK_ADDR` nodes by
  frame offset instead of wire id, and forwards a narrower integer load from a
  wider store at the same address by re-extending it to the load's own
  signedness.

- **16-byte masked-blit SIMD template (`src/frontend/c/c_synth.c`,
  `OP_VCMPEQZ`)**. The byte-wise conditional blit
  `*dst = *src ? *src : *dst; src += ss; dst += sd;` (and the constant-colour
  `? mask :` form) now runs 16 bytes per iteration when both pointer steps are
  exactly +1 and the destination does not overlap the source from above;
  otherwise a runtime guard falls back to the scalar loop. The ternary becomes
  a lane mask from the new `OP_VCMPEQZ` (NEON `cmeq.16b`, SSE2 `pcmpeqb`) fed
  to the existing bitwise vector selects. The counted-loop matcher also accepts
  `!=` loop conditions now, and hflip's -1 source step stays scalar.

- Punity 2D+DSP benchmark: **1.39x -> 0.77x vs Clang -O3** (10.81 vs 14.00 ms,
  faster than Clang); corpus geometric mean 0.881x (0.908x before).
  Verified with
  `tests/differential/run_tests.py` (native and wasm), the IR invariant and
  optimisation A/B suites, and `tools/run_suites.py`.

### Added

- **Six more adapted algorithms from AllAlgorithms/c
  (`examples/allalgorithms/`)**, each with a deterministic workload and a
  `<checksum> <ms>` line that matches Clang `-O3` bit for bit:
  `huffman_encoding.c` (recursive min-heap, bit packing, a pointer walk on
  decode), `bitonic_sort.c` (compare-exchange network whose swap condition is
  a coin flip), `radix_sort.c` (per-decimal-digit counting sort, renamed
  `radixSort()` because BSD libc already declares a `radixsort()`),
  `n_queens.c` (backtracking with three early-exit board scans per placement),
  `matmul.c` (dense `double` i-j-k product, a small leaf that is inlined into
  `main`) and `trie.c` (26-way pointer arrays, recursive delete).  They join
  the existing five under `tools/gap_diff.py --examples`.

- **Branch-entropy view and example scan in `tools/gap_diff.py`**.  The
  `[PGO] Branch Entropy Report` was printed by `--profile-use --heatmap` but
  never read back, so the corpus-wide picture had no entropy dimension.  The
  scan now parses it, summarises each hotspot's branches by class, flags the
  hard-to-predict branches that execute inside the hot loop with a
  `BRENTROPY(exec=…,H=…)` tag ranked by exposure
  (`(taken + not_taken) × H(p)`), prints them under `--entropy`, and writes
  them to the `--json` report.  `--examples` runs every file in
  `examples/allalgorithms/` as its own table and geomean.  `main` is now kept
  as a hotspot when it holds at least half of the `CritCost`, which is the
  case where the kernel was inlined into it; before, such a benchmark reported
  its setup code as the top hotspot.

- **`pass_loop_entry_peel` (`src/opt.c`)**: hot counted loops that open with an
  `if (iv == 0)` first-iteration test -- the `if (i == 0 || j == 0) tab[i][j] = 0`
  shape in table-filling code -- used to evaluate that test on every iteration,
  on a *taken* branch, and paid a second taken jump from each arm to a shared
  latch.  The pass peels the first iteration into the preheader, drops the now
  dead test from the loop body, and gives each arm that jumps to the latch its
  own copy of the latch so the hot arm falls through.  It is a pure CFG rewrite
  (copied nodes may only reference earlier nodes), needing no alias or range
  reasoning, and is gated on the existing heat model plus the canonical
  `FFLOP_RD iv -> ADD_IMM 1 -> FFLOP_WR iv` back edge.  `CF_PEEL_TRACE=1`
  reports why each candidate loop was or was not rewritten.  Measured with
  `tools/cmp_examples.py` on A/B binaries: exactly one of 29 programs changed
  code, `examples/allalgorithms/knapsack_01.c`, where the hot loop goes from
  19 instructions and 3 taken branches per iteration to 16 and 1, and runtime
  drops **10.5 -> 7.6 ms (1.50x -> 1.09x vs clang -O3)**; the other 28 are
  byte-identical.  The example corpus geomean improves from 1.266x to 1.209x.
  No golden-corpus program is affected.

- **V6b SIMD template for shifted-index max/min relaxation
  (`src/c_synth.c`)**.  DP updates of the form
  `dst[w] = max_int(c + src[w - k], cmp[w])`, with `c` and `k` loop-invariant
  scalars, were rejected by every template: the existing min/max matcher
  takes a scalar local and an unshifted index, and the general gates exclude
  the `max_int()` call.  The new template matches that exact token shape
  (plus the commutative addend and a `min` variant) and emits a 32-byte NEON/
  SSE loop that adds a splatted scalar to the shifted stream, min/maxes it
  against the compared stream and stores eight lanes at a time, followed by
  the exact scalar remainder.  The induction variable is advanced inside the
  vector loop so the tail starts at the first unprocessed element; pointer-
  based recovery was unreliable after LICM/CSE rewrote the pointer slots.
  `tests/programs/39_simd_shifted_max.c` pins identical checksums on ARM64,
  x86-64, wasm and RV64 (which takes the scalar path).  On a 4000-element
  kernel CFabric goes from 0.68 ms scalar to 0.11 ms vectorised, matching
  clang `-O3`; only the new test program matches V6b in the whole corpus.

- **Rematerialised stack-field spill reloads (`src/pnr.c`, `src/bitstream_arm64.c`)**.
  PnR spilled short-lived struct-field loads in register-saturated setup code
  (`bitmap_draw_single_` in the Punity benchmark spills 14 such loads per call
  at 245,760 calls/run): each one cost a frame store plus a reload per use.
  Nodes that are `MEM_LD(const_offset)` from a `STACK_ADDR` base are now marked
  `g_cf_remat`; the ARM64 emitter skips their definition and re-executes the
  load at each consumer with the correct sub-word scale, folding the base and
  field offsets into one displacement.  The address is recomputed at the use
  site (the base register's live range ends at the original definition), and
  the variadic call window's `sp` adjustment is compensated.  `CF_NO_REMAT=1`
  disables it for A/B measurement and `CF_PNR_CHECK=1` reports the count.
  Measured with `tools/cmp_examples.py`: Punity's object shrinks by 12
  instructions and the benchmark is consistently ~1.2-1.6% faster; all other
  28 corpus programs compile byte-identically.  Two correctness bugs found by
  the suites while validating it (wrong immediate scale for 32-bit loads; sp
  moved during variadic argument setup) are covered by the existing hosted
  ABI test, which exercises `struct tm` field loads through `localtime_r`.

- **`CF_NO_FP_POOL=1` forces FP constants through the register path
  (`src/bitstream_arm64.c`)**. FP constants normally become a one-instruction
  PC-relative literal-pool load; with this set they materialise via
  `movz/movk` + `fmov` instead - 2-3 instructions, but touching no memory. It
  exists because that machine code was otherwise unreachable, so no test or fuzz
  case ever executed it. Measured on World3: 58 pool loads -> 0 and +112
  instructions for **neutral** time (4.224 -> 4.202 ms, overlapping ranges), so
  clang's preference for zero pool loads is not where its 6% on that benchmark
  comes from.

- **Two-term FMA vectorisation and short-loop vector steps (`src/c_synth.c`)**.
  Two gaps kept the auto-vectoriser away from integrator-style loops:
  - Every template hardcoded a 32-byte or 64-byte step, so a short counted loop
    could never satisfy `iv < bound - (step-1)` and fell straight through to the
    scalar remainder. `simd_step_elems()` shrinks the step to a single 16-byte
    vector when the trip count is a small known constant; long and runtime
    bounds are unchanged.
  - No template matched a two-term update. New **V7** handles
    `dst[i] += x[i]*s1 (+|-) y[i]*s2` and `dst[i] += (x[i] (+|-) y[i]) * s`,
    broadcasting the loop-invariant scalars once, so the body is two fused
    multiply-adds. Applied to `float` and `double` arrays on ARM64 and x86-64.
  - `tests/programs/15_simd_autovec.c` grew vector+remainder coverage for both
    spellings at trip counts 3, 5, 17, 63, 65 and 67 (f32 and f64, stack and
    pointer receivers). cfabric emits 101 SIMD ops there, up from 46, and the
    differential suite matches `clang -O2` on ARM64 and x86-64.
- The vectoriser is now attempted *before* the small-loop unroller. Previously a
  3-trip loop was always unrolled, so it could never reach a vector template.
- **Lane extract/insert ops, `OP_VEXTR` and `OP_VINS` (`src/cfabric_ir.h`,
  `src/bitstream_arm64.c`, `src/bitstream_x64.c`)**. These are the missing half of
  the SIMD op set: until now a value could be broadcast (`OP_VSPLAT`) and reduced
  (`OP_VHSUM`), but no op could move a single lane in or out, so an array held in
  paired vector slots could not serve the non-isomorphic uses that dominate the
  3-Body inner loop (`px[j] - px[i]`, scalar uses, `printf`).
  `OP_VEXTR` lowers to `dup vD.2d, vN.d[lane]` and `OP_VINS` to
  `ins vD.d[lane], vS.d[0]` (plus one `mov vD.16b, vN.16b` when the base cannot be
  coalesced into the destination); x86-64 uses `movhlps`/`movapd`/`pshufd` to
  extract and `movsd`/`unpcklpd`/`insertps` to insert. Both encodings were taken
  from the assembler rather than recalled, and `pnr`/the GPU emitter classify
  `OP_VINS` as vector-producing (`OP_VEXTR` yields a scalar).
  No pass emits them yet, so codegen is unchanged: 15/15 benchmarks compile to
  byte-identical objects before and after.

### Fixed

- **A spilled vector slot silently produced garbage (`src/bitstream_arm64.c`,
  `src/pnr.c`)**. `FFLOP_RD`/`FFLOP_WR` for a 128-bit slot emitted a copy only
  when the slot had a register; on the spill path they emitted **nothing at all**,
  so the reader consumed whatever happened to be in the copy register. There was
  no 128-bit spill form to call: `A_LDR_Q`/`A_STR_Q` did not exist, only the
  64-bit `A_LDR_D`/`A_STR_D`, whose `imm12` scale is 8 rather than 16.
  - Added `A_LDR_Q`/`A_STR_Q` (`0x3DC00000`/`0x3D800000`) with their own address
    helper `a_stack_mem_q`/`a_frame_mem_q`, since the shared `a_stack_mem` scales
    the immediate by 8.
  - `load_fp_op`/`store_fp_dst` now pick the Q form for any wire produced by a
    vector op (`arm_op_is_vec`), and the slot spill path uses it too.
  - `pnr` reserves **two** 8-byte spill units for a 128-bit slot or wire so
    neighbouring slots cannot overlap (`pnr_op_is_vec`); vector slots and wires no
    longer share a unit with the next value.
  - New `CF_NO_VEC_PIN=1` forces every vector slot to spill, which is the only way
    to reach this path from a test. With it set, the previous build and
    `clang -O2` **disagree** on `tests/programs/15_simd_autovec.c` (the bug), and
    this build matches clang exactly. The whole differential suite passes with
    vector spilling forced on every program: 64/64 (32 ARM64 + 32 x86-64).
  - Neutral where nothing spills: 15/15 benchmarks byte-identical.
- **`dst[i] = <float literal>` never vectorised (`src/c_synth.c`)**. V1's fill
  template tested `in_len == 6` for the float-literal and identifier value
  cases, but `arr[i] = 0.0;` is 7 tokens (the semicolon is included in `in_len`),
  so both branches were dead and only `dst[i] = <int literal>` ever matched.
  Bytecode VM's 8-element fill now vectorises (+20 instructions, timing
  unchanged).

### Changed

- **Register file, phase 1 of the "double helix": vector slots may now take the
  combinational strand's tail, and they pin what they take (`src/pnr.c`).**
  Two changes, one kept and one measured and withdrawn on the same day:
  - **Kept:** vector slots now set `pinned_fp_mask`. They previously never did,
    which was safe *only* because `q4..q7` sit outside `ARM_FP_COMB`; a widening
    without the pin would let a combinational wire be handed a register a live
    vector slot already owned. This is a correctness invariant, not tuning.
  - **Reverted:** the pool itself, widened to `q4..q7` + `d24..d30` (11 slots).
    It stayed byte-identical on all 15 benchmarks, which said nothing either way,
    so the question was measured directly with the new `vec=`/`vec_hi=` columns
    of `CF_PNR_CHECK`: `15_simd_autovec.c` creates **seven** vector slots in one
    core and every one of them still colours inside `q4..q7`, because their live
    ranges do not overlap. No program in the 15 benchmarks or the 32-program test
    corpus ever spills a vector slot past `q7` (`vec_hi=0` everywhere), so the
    wider pool was capacity with no consumer. It is not carried; widening again
    is a two-line change once something actually creates overlapping pairs.
  - **Withdrawn:** letting *scalar* slots reach `d24..d30` as a last resort
    before spilling. The reasoning was that a spilled slot costs a store and a
    reload on every access, so stealing a combinational register must win. It
    does not. Measured on Raytracer `shade`, which is FP-saturated:

    | | slot regs | spilled FP slots | comb spills | insns | time |
    |---|---|---|---|---|---|
    | before | `d8..d23` (16) | 7 | 0 | 858 | 2.05 ms |
    | scalar strand crosses | `d8..d30` (23) | **0** | **5** | 1174 | **5.32 ms (+159.7%)** |

    Colouring every slot costs comb five registers in the hot loop, and the
    slots it rescued were the cold ones - so the trade is a large loss even
    though it strictly reduces the spill *count* (7 -> 0 slots, 0 -> 5 comb).
    This is the third measurement in this codebase where a count-based argument
    predicted the wrong direction; a slot must only take a combinational
    register if it is genuinely hotter than the wire that loses it, which needs
    the heat model rather than a tier list.

### Fixed

- **A core could allocate a stack frame 16 bytes too small, corrupting its
  caller's frame (`src/bitstream_arm64.c`)**. `body_frame` was an independent sum
  of the pieces rounded once, while `s_spill_base` and `s_local_mem_base` each
  round *up to 16* on the way, so that padding was never counted. A core could
  therefore place its last local at exactly `frame_size`; the reference case had
  a 368-byte frame and eleven accesses at `[sp, #0x170]` (`strb`, `strh`, `str w`
  on one slot). Writing one slot past the frame lands in the caller's frame.
  Under the JIT that clobbers CFabric's own stack canary: the program printed the
  **correct** answer and the driver then aborted, while `-c` produced a perfectly
  correct object file - which is why nothing in the object path or the benchmark
  suite ever noticed. Found by `tests/fuzz/fuzz_diff.py` after it gained an `fp`
  family and a knob matrix (int family, seed 13, case 56). The frame is now
  derived from the actual layout (`s_local_mem_base + local_mem_bytes`, rounded,
  plus the variadic area) instead of a parallel sum, with a `CF_PNR_CHECK`
  assertion that locals end inside the frame. **0/15 benchmarks change code** -
  no core in the suite had the padding overflow - so this is a correctness fix
  with no codegen churn.

- **Tooling counted inline data as instructions (`tools/cmp_examples.py`,
  `tools/simd_survey.py`)**. `OP_SWITCH_TBL` jump tables live inside `__text`, so
  otool decodes their entries as `udf` (`#0x30`, `#0x54`, …), and float literal
  pools decode as `.long`. Both were being counted as executed instructions,
  inflating cfabric's totals while clang's jump tables - which sit in a data
  section - were not. Nothing in `src/` emits a genuine `udf`, so both are now
  skipped; padding `nop`s are still counted because they occupy issue slots.
  Effect on cfabric objects: Bytecode VM 278 -> 262, Raytracer 858 -> 788,
  World3 1070 -> 989, 3-Body 866 -> 841, and clang's counts unchanged.
  The qualitative findings survive (Bytecode still emits *fewer* instructions
  than clang, 262 vs 365, while running 1.15x slower), but the absolute ratios
  quoted earlier in this file are inflated by 1-8% depending on how much
  constant data a program carries. Instruction counts remain a weak proxy for
  time regardless: Mandelbrot emits 2.92x clang's instructions and is 8% faster.

- **A misaligned 128-bit spill segfaulted the generated program
  (`src/bitstream_arm64.c`, `src/pnr.c`)**. Found by auditing the claim that the
  previous commit's vec-slot work had "landed as capability" - it had not.
  `s_spill_base` was `s_extra_int_base + num_extra_flops * 8`, i.e. only
  8-byte granular, and a vector slot or wire is 16 bytes accessed with
  `ldr q`/`str q`, which fault on a 16-byte-misaligned address.  Sudoku DLX was
  the one benchmark shaped so that it crashed (segfault, exit 139) under
  `CF_NO_VEC_PIN=1`:
  - round `s_spill_base` up to 16 bytes;
  - **and** give a 16-byte spill an even 8-byte index, which is the part that
    actually mattered: a preceding scalar spill could leave `num_extra_flops`
    or `num_spills` odd, so the value started 8 bytes past a 16-byte boundary;
  - every vector spill address is now verified at frame setup and a misalignment
    is a `cf_die` rather than a runtime segfault.  Reverting the fix reproduces
    the old crash as the diagnostic `spill base 0x78 is not 16-byte aligned`.
  Verified: all 16 benchmarks produce identical checksums with and without
  `CF_NO_VEC_PIN=1`, codegen is unchanged for the other 15 (`0/15 changed`), and
  the x86-64 backend is rebuilt and clean.
- **`cf_op_name` was missing three op names (`src/netlist_dump.c`)**. The table is
  positional, so the absent `VMIN`, `VMAX` and `SWITCH_TBL` entries shifted every
  name from index 93 onward - `OP_VHSUM` printed as `PEEK8`, `OP_SWITCH_TBL` as
  `ATOMIC_LD`, and the tail ops as `?`.  Names are now complete and the table is
  sized from its initialiser with a compile-time check
  (`1 / (array length == OP_COUNT)`), so a future op added without a name fails
  the build instead of silently misattributing names.

### Removed

- **`OP_VEXTR` / `OP_VINS` (`src/cfabric_ir.h`, `src/bitstream_arm64.c`,
  `src/bitstream_x64.c`, `src/pnr.c`, `src/gpu_emitter.c`)**. Added one commit
  earlier as groundwork for paired vector slots, but they have **zero producers**
  (`emit_node(OP_VEXTR/OP_VINS)` appears 0 times in the tree), so the emitter
  cases had never executed and their encodings were only ever checked against the
  assembler textually. With the pairing work closed, nothing will emit them.
  Unreachable and untested code does not stay on `main` - the same rule that
  removed pass 4e and the reciprocal-CSE pass.

### Added

- **`test_vector_spill_path` (`tests/integration/test_tooling.py`)**. Nothing in `tests/`,
  `tools/` or the `Makefile` referenced `CF_NO_VEC_PIN`, so the entire 128-bit
  spill path had no automated coverage - which is how the segfault survived a
  commit that claimed the path was tested. The test compiles a vector-bearing
  program normally and with forced spilling, **fails if the two objects are
  identical** (i.e. if the program stopped exercising the path, rather than
  passing vacuously), and then requires both to print the same result.

### Notes

- **The three remaining slow benchmarks are memory/dependency bound, not
  codegen bound.** Sampling native binaries built from cfabric's own objects
  (`sample(1)`, per-address) locates the hot instruction in each:

  | benchmark | hot instruction | why codegen cannot help |
  |---|---|---|
  | N-S 3D 24^3 | `str d10,[x19,x9,lsl#3]` / `ldr d18,[x19,x10,lsl#3]` | stencil loads and stores of the data array itself |
  | Sudoku DLX | `ldr x9,[x19,x26,lsl#3]` after `ldr x26,[x20,#8]` | two dependent loads: a pointer chase |
  | World3 | `ldr d27,[x5,#0x40]` feeding `fdiv` | data loads feeding divides |

  The only *measurable* divergence from clang in that code was FP constants
  coming from the literal pool (World3: 58 against clang's 0). Forcing the
  register path removes all 58 and measures neutral, so that is not the gap
  either. Consistent with this session's general finding that instruction-level
  differences do not predict this core's time (Mandelbrot emits 2.92x clang's
  instructions and runs 8% faster).


- **The "fourth dimension" (pad 3-element state to 4) was measured and does not
  pay, because the loops it enables are not where the time goes.** The idea was
  sound on paper: a `double[3]` splits as one vector pair plus one scalar
  remainder, so vectorising it saves only 1/3 of the accesses while a padded
  `double[4]` would split as two whole pairs. The 3-Body is literally a 3D
  vector, so promoting it to 4D looked like the fix for three earlier failed
  attempts.

  A padded variant was built by hand (twelve arrays to `[4]`, the padding lane
  zeroed, the two element-wise update loops widened to 4 trips, and the pair,
  energy and checksum loops left at 3 so the pad can never reach the result):

  | | instructions | time | checksum |
  |---|---|---|---|
  | cfabric, 3-element | 674 | 6.394 ms | 18446744073700711904 |
  | cfabric, 4-element padded | 714 | **6.390 ms** | 18446744073700711904 |
  | clang -O3, 3-element | - | 4.787 ms | 18446744073700711904 |
  | clang -O3, 4-element padded | - | 4.761 ms | 18446744073700711904 |

  Padding costs 6% more instructions, changes the checksum by nothing, and moves
  the clock by nothing - for clang too, which already vectorises the 3-element
  form (61 SIMD ops in `bench_kernel`).

  Attribution says why. Deleting the body of `tb_accel` (the `i<j` pair loop with
  its `sqrt` and `1.0/(r2*sqrt(r2))`) takes 6.398 ms down to **1.743 ms**, so the
  pair loop is **~73%** of the runtime and the two element-wise update loops that
  padding and vectorising would actually touch are at most 27%. `tb_accel` is a
  three-element `sqrt`/divide dependency chain, and it is not pad-able: three
  bodies is the algorithmic size, not a layout choice. clang agrees - it emits 61
  SIMD ops in `bench_kernel` and **zero** in `tb_accel`.

  So the 3-Body's 1.34x is dominated by a chain that neither layout padding nor
  2-wide vectorisation addresses. What is left there is an approximation
  (`rsqrt`), which the checksum gate forbids, or an instruction scheduler for the
  dependency chain, which is a different project.

- **Algorithm substitution has no viable first instance in this suite, and P5 is
  closed on evidence.** It was proposed as the only route past ~0.87 geomean,
  on the strength of Floyd-Warshall running 4x faster than clang (0.24x). Reading
  the kernels shows that 0.24x is clang being bad at that loop, not a technique
  that generalises. Every candidate, checked against the actual source:

  | kernel | substitution candidate | verdict |
  |---|---|---|
  | Floyd-Warshall | cache-blocked Floyd | already 0.24x - nothing left to win |
  | N-S 3D `lin_solve` | block the Gauss-Seidel sweep | **unsafe**: the sweep is in place and reads `x[idx+-1]`, `x[idx+-S]`, `x[idx+-S2]` that this same sweep already wrote, so any reordering changes the result and fails the checksum gate |
  | N-S 3D `advect`/`project` | block the order-independent passes | **no gain**: already a forward stream in k-j-i order over a 110 KB working set (fits L2), with reuse distances of one plane (4.6 KB). Blocking a stream does not help |
  | Bytecode VM | direct threading (computed goto) | real but out of reach: needs recognising an interpreter dispatch loop in arbitrary user C and duplicating each case body at each dispatch site. ~19% on one benchmark |
  | Sudoku DLX | none | pointer chasing over a DLX matrix; the cost is the dependency chain |
  | 3-Body | none | it is an O(n^2) pair loop; the fix is width, not algorithm |
  | World3 | none | straight-line table interpolation |

  The measurement that decides it: on N-S 3D, `clang -O3` emits **2880
  instructions of which 378 are vector ops**, while cfabric emits **1150 with
  zero vector ops**. Three of the five benchmarks we lose (3-Body 1.36x, N-S 3D
  1.12x, World3 1.06x) are codegen-shaped - width and register residency - and
  the other two (Bytecode 1.17x, Sudoku DLX 1.12x) are dispatch and memory
  shaped. None is algorithm-shaped.

- **The `-ffast-math` lever on World3 is not reciprocal CSE, and P1 was measured
  and withdrawn.** World3 runs 32% faster under `clang -O3 -ffast-math`
  (3.97 -> 2.68 ms), so it looked like the cheapest available win. Isolating it
  one flag at a time says otherwise:

  | clang flags added to `-O3` | World3 median |
  |---|---|
  | (none) | 3.97 ms |
  | `-freciprocal-math` | 3.49 ms (-12%) |
  | `-ffinite-math-only` | 3.87 ms |
  | `-fassociative-math`, `-fno-math-errno`, `-ffp-contract=fast`, `-fno-trapping-math`, `-fno-signed-zeros`, `-fno-rounding-math`, `-fcx-limited-range` | 3.96-3.99 ms (nothing) |
  | all of the above combined | 3.35 ms |
  | `-funsafe-math-optimizations` alone | **2.82 ms (-29%)** |
  | `-ffast-math` | 2.68 ms (-32%) |

  `-funsafe-math-optimizations` is the real lever, and **no combination of the
  individual flags it decomposes into reproduces it**, so the win depends on an
  interaction (most likely enabling FP reduction vectorisation or branch
  elimination in the interpolation hot path) rather than on any single rewrite.

  A reciprocal-CSE pass was implemented and measured: it rewrote every division
  whose divisor is a float constant (`x / 3.0` -> `x * 0.333...`, folded at
  compile time) plus every divisor with two or more uses, taking World3 from
  **35 divisions to 21** (clang reaches 11) with the checksum unchanged at
  74507. Wall clock moved **+0.4%** - i.e. nothing. Division throughput is not
  this machine's bottleneck; deleting 14 of 35 divisions is invisible.

  The pass was reverted rather than shipped, because an environment-gated
  transform that measures zero is dead code. Two findings are worth keeping: a
  divisor that appears in several divisions is *not* recognisable by wire
  identity, since each use re-reads the variable through its own `FFLOP_RD`
  (grouping needs slot-read CSE first); and `fdiv` on Apple silicon is cheap
  enough that count-based reasoning about it is unreliable - measure, do not
  count.

- **Why paired vector slots are not switched on yet, despite the groundwork.**
  A `double A[3]` could be held as one `vec2` plus one scalar (2 registers
  instead of 3), which is the only way to fit the 3-Body's 36 loop-carried
  doubles into the register file (12 pairs + 12 singles = 24). The lane ops now
  exist and 128-bit spilling is correct, but two structural pieces are still
  missing and neither is a small edit:
  - **Pool width.** Vector slots were capped at `ARM_VEC_PIN[4]` (`q4..q7`, i.e. 8
    doubles). They now also reach `d24..d30`, giving 11 candidates (22 doubles),
    and they pin what they take - but pairing needs ~12 pairs *plus* scalar slots,
    and the remaining candidates are `d8..d15`, the callee-saved FP slot tier.
    Taking those is the trade that was measured twice and reverted both times:
    widening the scalar pool by `d24..d30` turned Raytracer from 2.10 ms into
    5.25 ms, and repeating it in this branch produced 2.05 ms -> 5.32 ms. A vector
    pool has to come out of an allocator that knows which value is hotter, not
    from another tier list.
  - **A value-level vectoriser.** `try_synth_simd_for` matches *memory* access
    patterns (`dst[i] op= src[i]`) with an induction variable. Slots are
    register values, so the update loops would need a pass that rewrites
    slot-to-slot arithmetic, which is a new pass rather than a new template.
    Pairing without it measures worse: `px[k]` becomes `dup` (same cost as the
    `ldr` it replaces) while `px[k] = v` becomes `mov` + `ins` (one more
    instruction than the `str` it replaces), and the win only appears once the
    2-wide arithmetic absorbs the pair.

- **Why the 3-Body kernel is still 1.33x off `clang -O3`, measured rather than
  assumed.** The kernel's `for (i = 0; i < 3; i++)` bodies hold three statements
  (one per component), so no single-statement template applies. A
  multi-statement split was implemented (distribute the loop, one vector loop
  per statement, guarded by a write/read independence check) and then **removed**
  because it measured neutral-to-worse: Navier-Stokes 3D 24^3 grew 1150 -> 1318
  instructions and 5.8 -> 6.5 KB, N-S 64x64 1294 -> 1390 instructions, with no
  wall-clock gain anywhere in the 15-benchmark suite.
  The reason is structural: a 3-trip loop yields only 1.5 vector iterations, and
  because stack addressing is already folded into each scalar load/store
  (`ldr d0, [sp, #off]` is one instruction), halving the access count does not
  pay for the added pointer materialisation, induction-variable recovery and
  scalar-remainder loop. The 99 memory operations per step are not an addressing
  artefact - they are 36 loop-carried doubles living in a 288-byte stack frame.
  Closing the gap requires the arrays register-resident as paired 2-wide vector
  slots (36 doubles -> 12 pairs + 12 singles = 24 registers, which fits the 32
  the file provides), i.e. a vector-slot pool wider than today's
  `ARM_VEC_PIN[4]` and a pairing pass - not a wider scalar step.
- **Straight-line chunk emission was also tried and also loses.** Instead of a
  vector loop plus remainder loop, the chunks for a constant trip count can be
  emitted with no loop control at all (vector chunk, then the exact scalar tail,
  every access folded to `base + immediate`). Implemented, measured, reverted:
  the 3-Body step loop went 209 -> 232 instructions and 6.55 -> 7.35 ms even
  after teaching the ARM64 frame folding to accept `OP_VLOAD`/`OP_VSTORE` bases
  (232 -> 221), because a 3-element array splits as one pair plus one scalar, so
  the saving is only 1/3 of the accesses while the element-2 remainder, the
  `dup` broadcasts (re-done every outer step, since the splat is inside the step
  loop) and their register pressure are all added. Two of the three components
  also re-associated into an extra `fadd`.
  The consistent result across all three attempts is that for 3-element arrays
  the scalar code is already tight: addressing is folded into the load/store, so
  each element update is 3 loads + 2 FP ops + 1 store. Halving that needs the
  values in registers, and pairing them needs lane extract/insert (`OP_VEXTR` /
  `OP_VINS` do not exist) for the non-isomorphic uses such as `px[j] - px[i]`.
  That is the remaining work, and it is a feature branch of its own.
- **Wire fanout is already unrestricted, so there is no win in "letting a node
  drive several nodes".** A wire is its producer's node index; the IR has no
  destination field, so any number of consumers can read one node. Measured on
  the 3-Body kernel: 135 of 493 consumed wires (27%) have fanout >= 2, maximum
  **9**, and `OP_COPY` measures **0**, so nothing is duplicated to satisfy a
  single-sink rule. Inside the 312-node hot loop 65 wires (21%) fan out, 31 of
  them `STACK_ADDR` - one frame base feeding many `[sp, #off]` accesses, which
  is exactly what the ARM64 addressing fold converts into folded immediates.
  `CritCost` deliberately charges each node once (`heat * latency`), since a
  node executes once however many consumers read it. Fusion that requires
  `uses == 1` is not a limitation either: a value read twice cannot be deleted.
  Separately, spilling is not the loop's constraint - the hot loop body holds
  only **1** `REG_SPILLED` node of 312 (15 in the whole core, 9 of them
  single-use in the prologue, executed once per call), so spill-forwarding was
  measured and not worth building.

### Fixed

- **PGO heat maps reported hot kernels as cold (`src/opt.c`)**. Two independent
  defects hid loops in `--profile-use` output:
  - Counters were keyed by the ordinal among *all* labels, so any layout change
    between the training build and the optimized build (heat-driven inlining is
    exactly such a change) remapped every count onto the wrong label — usually
    onto labels that are not loops, which silently disabled propagation.
    `cf_pgo_save()` and `cf_compute_core_heat()` now both key on the ordinal
    among loop headers.
  - Propagation copied only the header's own heat across `[header, back-edge]`
    and never credited unmeasured loops, so a body could stay at the core-entry
    count. Heat is now propagated outermost-first (body = max(measured count,
    inherited heat)) with unmeasured loops inheriting their enclosing trip
    count. On `bench/benchmark_vs_clang.py`'s 3-Body Orbit (200k steps)
    `CritCost` moves from `138,840` to `1.05e10`, 5/5 loop headers bind, and 169
    body nodes land in the `10M+` band instead of 3. The report prints
    `[PGO] N/M loop headers bound to measured counts`.
- **`CritCost` ignored spill traffic** (`src/opt.c`): spilled nodes are charged
  a store+reload (`+8` latency). Previously a 65-spill kernel executing in
  10.5 ms was reported as cheaper than a 1-spill kernel in 6.5 ms. The heat map
  also gained a `Spills` column and now reports the register pool the allocator
  can actually colour (ARM64 `12i 16f` instead of `10i 8f`).

### Changed

- **`pass_sroa()` can now promote arrays and structs at all** (`src/opt.c`).
  The synthesizer materialises a stack base once and `COPY`s it per access, and
  the taint analysis treated any non-memory use of the base as an escape — so
  every array base looked address-taken and `SROA` never fired (a 9-element
  array stayed in the frame no matter how hot). A `COPY` that feeds nothing but
  a direct memory base is now transparent. Promotion is budgeted at half of each
  architecture's register pool, because promoted slices compete with the
  function's own temporaries: promoting 16 slices of a 36-double kernel is a
  1.9x *regression* (12.4 ms vs 6.5 ms) and taking registers away from an
  already-saturated core (`shade` sits at 8/16 fp) turns 2.10 ms into 5.25 ms,
  so 8 is the sweet spot.
- **Triangular counted loops unroll** (`src/c_synth.c`): `for (j = i + 1; j < 3;
  j++)` inside an unrolled outer loop has an affine init; folding it against the
  now-constant `i` gives a constant trip count, so the 3-body force loop becomes
  straight-line code with constant array indices (the precondition for `SROA`).
  Counted loops whose folded init already reaches the bound are eliminated
  outright instead of being emitted as a residual empty loop.
- **Stack-relative addressing modes** (`src/bitstream_arm64.c`): a `STACK_ADDR`
  whose every use is a direct frame access now folds into the memory operand
  (`ldr d0, [sp, #0xNN+8]`) instead of materialising `add xN, sp, #0xNN` and
  then indexing off xN, and the freed base registers relieve integer pressure.
  A base is folded only when all uses are foldable (unsigned, naturally aligned,
  12-bit scaled offset), so escaping addresses and large frames are untouched.
  Verified against the parent commit `d709c9c`: on the 3-Body kernel the hot loop
  drops **398 → 209 instructions** and **`add` 107 → 1**, and the whole
  `bench_kernel` core 846 → 670 instructions (−20.4%). (An earlier draft of this
  entry quoted 552 → 502 and `add` 70 → 17 from an intermediate build; those
  absolute numbers are not reproducible and are superseded by the above.)
- **ARM64 FP register ownership documented and made measurable**
  (`src/pnr.c`). The 32 FP registers serve four consumers (emitter scratch
  `d0..d2`, ABI/leaf `d3..d7`, callee-saved slots `d8..d15`, caller-saved slot
  overflow `d16..d23`, combinational wires `d16..d31`) and the lists overlap by
  design, which is why widening one pool silently starves another — handing
  slots `d24..d30` cost the raytracer 2.10 → 5.25 ms. The tiers are now named
  and documented in one place, and `CF_PNR_CHECK=1` prints a per-core profile:

  ```text
  [pnr] bench_kernel  fp_slots=21 slots=0x00ff3ff8 comb=0xffff07f8 free=0x0000c007
                      spills=3 (fp_spilled=0 int_spilled=0)
  ```

  That profile reframes the 3-body problem: the file is already fully
  subscribed (21 slot + 24 comb registers, only `d14`/`d15` idle), so a wider
  slot pool has nothing to take that something else is not already using. The
  suite as a whole spills 20 Flip-Flop slots (Raytracer 7 FP; Mandelbrot 5,
  Navier-Stokes 3D 5, Navier-Stokes 64² 2, Sudoku DLX 1 int) plus a dozen
  short-lived values — small enough that rescuing them is worth about a
  percent, which is what pass 4e recovers. `CF_PNR_CHECK` is the instrument
  for that work.
- **Spilled-value rescue (pass 4e) was tried and then removed** (`src/pnr.c`).
  After the allocation scan every assignment is final, so a register that no
  value and no slot uses anywhere in the core can be handed to a spilled value
  with no interference at all — a safe inverse of widening a pool. It worked as
  designed and cost 101 lines to remove 4 instructions (3-Body 674 → 670) with
  **no measurable wall-clock change**, because the two loads it saved per step
  were already hidden by out-of-order execution. Removed on review: an allocator
  pass that no measurement can distinguish from noise is not worth maintaining.
  `CF_PNR_CHECK=1` (kept) is what made that call possible.
- **Why the 3-body still trails clang by 1.33x, measured rather than assumed.**
  The existing front-end vectoriser (`try_synth_simd_for`) is not the answer
  here: it consumes `lanes*2` elements per vector iteration (4 doubles for
  `VEC_F64x2`), so a 3-trip loop never enters the vector body at all, and its
  vectors are transient per statement, so they do not reduce the 36
  loop-carried doubles that the register file cannot hold. Closing the gap needs
  loop-carried vector phis (18 register pairs instead of 36 scalars) — a real
  loop vectoriser, not another statement pattern. The kernel is also issue-bound
  already (~4.8 IPC over 469 dynamic instructions per step), so only removing
  instructions helps, not re-scheduling them.
- **Measured effect, verified per commit against `d709c9c`.** All 15 benchmarks
  change code (none is byte-identical to the parent):
  - 3-Body Orbit: `bench_kernel` 846 → 670 instructions, hot loop 398 → 209,
    wall clock **6.86–7.67 ms → 6.52–6.63 ms (−4.4%)**, sample ranges disjoint
    over 30 interleaved runs. This is the fold + SROA + unroll + loop-elimination
    set working together; against `clang -O3` it is 1.41x → 1.33x.
  - Prime_Sieve 1M: **−14.1%** (1.06 → 0.91 ms, ranges disjoint), from the SIMD
    short-loop step.
  - The other 13 examples are within this machine's noise: their instruction
    counts move (Raytracer 882 → 858, World3 1082 → 1070, Mandelbrot 428 → 424,
    fib 113 → 109, QuickSort 278 → 274) but no wall-clock change can be
    resolved below ~2%.
  An earlier draft of this entry claimed "Sudoku DLX −11.9%, World3 −8.9%,
  Raytracer −5.0%, Navier-Stokes 3D −5.0%, mean −3.6%, no benchmark slower".
  Those per-benchmark figures are below the resolvable noise floor of an
  out-of-process run (identical code spreads up to 4.7% run to run, and up to
  14% between runs), so they are withdrawn; the two figures above are the ones
  that survive a disjoint-range test. `tools/cmp_examples.py` now enforces that
  rule — it reports timing only for examples whose object code changed, and
  calls a delta real only when the two sample ranges do not overlap.

### Added

- **`tools/cmp_examples.py`: a per-example A/B gate that refuses to report noise
  as a speedup.** It compiles every benchmark with two compiler binaries,
  compares the object files byte for byte, and prints wall clock *only* for the
  examples whose machine code actually differs — and even then a delta is called
  real only when the two sample ranges do not overlap. Both rules exist because
  they were violated: a review of the 2026-12-04 commits found per-benchmark
  percentages quoted from deltas that identical code produced, and a
  same-binary repeat spreads 4.7% run to run while cross-run spreads reach 14%.
  Usage: `python3 tools/cmp_examples.py A B [--reps N] [--tol PCT]`; exit status
  1 if an example whose code changed is slower than `--tol`.
- **Windows x64 cross-target (`--target=x86_64-windows`)**: PE32+ executable
  writer with `--exe` (`ucrtbase.dll`/`kernel32.dll` imports and an entry stub
  that runs global initializers), COFF relocatable objects for `-c`, and
  multi-TU `--link` images. Adds the Microsoft x64 ABI (positional argument
  slots, shadow space, varargs GPR duplicates, guard-page stack probes), the
  LLP64 data model (`long` 32-bit, pointers/`size_t` 64-bit, `wchar_t` 16-bit),
  a UCRT virtual-header surface, and `make test-windows` (Wine execution when
  available). See [`docs/windows-target.md`](docs/windows-target.md).

- **Native executable & JIT codegen optimizations (register allocation, IR, and ARM64/x86-64 lowering)**:
  - **Register allocation (`src/pnr.c`)**: caller-saved Flip-Flop pools with topological parallel-move parameter unpacking (`bitstream_arm64.c`, `bitstream_x64.c`) keeping leaves frameless (`x1..x5`/`d3..d7` and overflow `x15..x14`/`d16..d23` on ARM64; `t3..t6`/`ft3..ft7` on RV64; `xmm4..xmm11` capped on x86-64), zero-copy ABI coalescing (`4b-abi` for `OP_RET`/`OP_ARG`/call results), `4c` cross-call callee-saved combinational allocation, and linear-scan spill-slot recycling (`spill_free_at[256]`) reducing x86-64 `raytracer` `shade()` spills from `44` to `2`.
  - **IR passes (`src/opt.c`, `src/cfabric_ir.h`, `src/c_synth.c`)**: known-bits / demanded-bits width-extension elimination (`s_val_width` + 2-pass `slot_width`), static BSS packing (`lcf_static_bss` / `.Lcf_static_bss` via `cf_layout_static_bss()` when parallel object workers are inactive), whole-TU `addr_taken` analysis (`cf_compute_global_addr_taken()`) & object/static-aware `mem_bases_disjoint()`, 4 KB (`ARCH_ARM64`) / 2 KB (`ARCH_RV64`) sliding-window global anchor hoisting in both object and JIT modes, Scalar Replacement of Aggregates (`pass_sroa()`, up to 8 int + 8 fp `FlopSlot`s), multi-round & single-callsite inlining with dead static core pruning, sibling tail-call optimization (`pass_sibling_tail_calls()`), and `pass_cfg_peephole()`.
  - **ARM64 & x86-64 lowering (`src/bitstream_arm64*.c/inc`, `src/bitstream_x64.c`)**: per-core inline FP literal pools and direct `bl` for non-weak externs in objects, `RELOC_GLOBAL_LDST` `adrp+ldr/str` folding, general logical immediates (`cf_arm64_encode_logical_imm()`), `fcmp #0.0`, `tbz`/`tbnz`/`tst` branch fusion, direct frameless `ret`, fast-path entry shrink-wrapping (`try_emit_arm64_shrink_wrap()`), sibling tail calls (`AFIX_CORE_B26` / `XFIX_CORE_REL32`), and ARM64 `cinc`, `ccmp`, and adjacent aligned `ldp`/`ldpsw`/`stp` pairing (`gb_cli.o` total instructions `-25.4%` from `12,391` to `9,240`; `adrp` `1,327` to `497`, under Clang `-O3`'s `498`).
  - **Standalone `--parallel` executables (`src/main.c`)**: self-contained pthread `cf_run_parallel()` helper wired into `link_native()`, Linux `--exe`, and `-c` (`-lpthread`), verified in `tests/core/test_parallel.py`.
- **Oracle and fuzz coverage**: `make test-oracles` aggregates the Xtensa and
  RV64 encoder oracles and both bare-metal QEMU suites, treating a missing
  optional tool as a skip. A new Linux CI `oracles` job installs
  `qemu-system-misc` and LLVM, and a nightly workflow runs four 200-case fuzz
  seeds on macOS (native, x86-64 and Wasm) plus the macOS oracle and Metal
  suites. `tests/fuzz/fuzz_diff.py` now also generates structs (including by-value
  parameters/returns), bit-fields, fixed-array pointers, switch dispatch,
  block-scoped tags/typedefs/enumerators, and tentative/repeated declarations.
- **`<float.h>` virtual header**: the C99 floating limits (`FLT_*`, `DBL_*`,
  `LDBL_*`, `DECIMAL_DIG`, `FLT_ROUNDS`, `FLT_EVAL_METHOD`, plus the C11
  `*_TRUE_MIN`/`*_HAS_SUBNORM`/`*_DECIMAL_DIG` forms). `long double` is
  represented as binary64, so the `LDBL_*` values mirror `DBL_*`. Covered by
  `tests/programs/31_float_limits.c` on ARM64, x86-64 and Wasm.
- **C11 `_Static_assert` / `static_assert`**: parsed at file scope, block
  scope and inside struct/union bodies, with the failing message and source
  line in the diagnostic. `<assert.h>` now defines the lower-case
  `static_assert` macro. Covered by `tests/integration/test_tooling.py`.
- **Clearer language diagnostics**: a non-constant array bound now reports
  that variable-length arrays are unsupported instead of a generic
  non-constant-expression error, and Xtensa memory operations on 64-bit
  integers or floating-point values name the missing feature instead of an
  internal memory-kind number.
- **`--density` compact encodings**: an opt-in, per-target code-size mode.
  Xtensa gains the 16-bit Code Density forms (`addi.n`, `movi.n`, `l32i.n`,
  `s32i.n`, `add.n`, `mov.n`, `ret.n`, `nop.n`) plus forward `beqz.n`/`bnez.n`
  selected by a measured two-pass layout (`XFIX_BR6`). RV64 gains the RVC
  subset (`src/rv64_enc.c`: ALU/immediate/move/shift forms, compressed
  loads/stores including the `sp` forms, `c.addi16sp`/`c.addi4spn`,
  `c.j`/`c.beqz`/`c.bnez`, `c.jr`/`c.jalr`; `EF_RISCV_RVC` is set). x86-64
  shortens backward branches to `rel8`, uses sign-extended `imm8` ALU forms,
  `sub/add rsp, imm8`, and 4-byte loop/function alignment. ARM64 has no
  16-bit ISA, so it drops the 16-byte loop/function alignment padding.
  The default output is byte-identical; `make density-report` prints the
  before/after for every target. The assembler oracles cover the narrow forms
  (`make test-xtensa-enc`, 89/89; `make test-rv64-enc`, 49/49) and both QEMU
  suites run every program in both modes (`make test-xtensa-qemu`, 18 × 2;
  RV64 24 kernels).
- **ESP32 / Xtensa backend (integer subset)**: `ARCH_XTENSA`, an ILP32 data
  model (4-byte pointers, `long` and `size_t`; unsigned `char`), the ESP32
  target macros, a call0 PnR partition (`a12..a15` pinned, `a8..a11`
  combinational), a direct encoder (`src/xtensa_enc.c`), an integer emitter
  (`src/bitstream_xtensa.c`) and an ELF32 bare-metal writer
  (`src/bm_xtensa.c`). `--arch=xtensa --bare-metal -o firmware.elf` compiles
  and boots under `qemu-system-xtensa -M sim`. Not yet: ESP-IDF / windowed ABI,
  floating point, 64-bit integers, global initializers and libc. See
  [`docs/xtensa-plan.md`](docs/xtensa-plan.md).

### Fixed

- **Block-scoped tags, typedefs and enumerators**: an inner `struct`/`union`
  definition reused and overwrote the outer record, so later uses of the outer
  tag failed (`struct/union 'S' has no field 'a'`); inner typedefs and enum
  constants similarly leaked their new meaning into the enclosing scope. Tags,
  typedefs and enumerators now carry a block-scope chain: an inner declaration
  shadows the outer one, and the outer binding is restored at block exit.
  Parameter-list tag definitions are scoped to the prototype (and remain
  visible in the body of a definition) instead of leaking to file scope.
  Duplicate same-scope struct/union definitions and same-block enumerator
  redeclarations are diagnosed. New `tests/programs/32_scoped_symbols.c`; the
  redeclaration suite covers the tag/enumerator diagnostics.
- **Tentative definitions and redefinition diagnostics**: repeated file-scope
  declarations were resolved only by the native-object writer, so in JIT mode
  `int g; int g = 3;` read the zero-initialized tentative definition (`0`
  instead of `3`). The replacement chain now applies in every output mode and
  handles both orders, incomplete-array completion (`int a[]; int a[3];`) and
  file-scope `static` objects. Redefinitions that C requires a diagnostic for
  now fail instead of silently letting one declaration win: initialized
  globals, incompatible global types, duplicate functions, conflicting
  prototype/definition signatures, function/object kind clashes,
  `static`/non-static linkage changes, duplicate locals and parameters,
  duplicate struct/union members, and duplicate enumerators in one list.
  Legal shadowing in nested blocks and in a loop body is unchanged. New
  `tests/frontends/c/test_redeclarations.py` and `tests/programs/30_declarations.c`.
- **`<stdlib.h>` no longer declares `mkdir`**: it belongs to `<sys/stat.h>`,
  and the two declarations disagreed (`unsigned int` vs `mode_t`), so a
  translation unit including both headers failed. `<sys/stat.h>` keeps the
  correct `mode_t` prototype.
- **Metal threadgroup sizing**: the single- and batched-launch paths chose one
  thread per threadgroup whenever the grid was not a multiple of 256;
  `dispatchThreads:` handles a partial last group, so the group size is now
  `min(total, 256)`.
- **GPU persistent-wait polling**: the 5-second deadline check ran
  `clock_gettime` on every spin of the wait loop (HIP and Metal); it now runs
  every 2^16 spins, leaving the hot loop to the device-side writers.
- **Metal/HIP pipeline caches** now hold four entries (LRU) instead of one,
  so alternating two kernels no longer recompiles both on every launch.
- **Per-core tail-call flag** (`IPCore.has_tail_call`): a self tail call
  requires a real frame only in the core that contains `OP_CORE_TAIL` — the
  flag used to be the global tail-call counter, which forced a frame onto
  every leaf function in the program the moment one function anywhere
  became tail-recursive.
- **`pass_licm` single-entry check** now scans each candidate loop's own body
  (via an earliest-branch-position index) instead of the whole core per loop;
  measured 1.94× faster on a 480-loop function, identical generated code.
- **Wasm shadow stack**: the frame base local captured the stack pointer
  *before* the frame was reserved, so every frame's local memory was
  addressed upward from its entry `$sp` — colliding with the caller's frame
  whenever a callee's frame was larger, and pushing the topmost frame's
  locals past the top of the 1 MiB shadow stack. Trapped as "memory access
  out of bounds" once a frame exceeded the ~61 KB page-rounding slack above
  `stack_top` (e.g. a 16,000-int local). The prologue now captures the
  decremented pointer (`local.tee`) and the epilogue restores base + size,
  so every frame nests strictly inside [stack_top − 1 MiB, stack_top);
  400 KB frames now run. Game Boy wasm parity unchanged (same state hashes,
  cycle counts and framebuffer FNV).
- x86-64 emitter: spilled operands are now folded directly into memory
  operands (`add/sub/and/or/xor/mul/cmp/br_cmp` with `OP r64, r/m64`;
  `addsd/subsd/...` and `ucomisd` with `[rbp − disp]`) instead of being
  loaded into a scratch register first. Performance-neutral on the
  spill-light benchmark kernels (interleaved A/B geomean 0.998×), ~64–128 B
  smaller code on spill-heavy functions; kept for the code-size win.
- x86-64 register allocation: a two-operand op whose input wire dies at the
  node now ties its destination to the input's register, removing the
  leading `mov` on the destructive SSE/ALU forms (raytracer x64 −144 B,
  sudoku_dlx −64 B). Also performance-neutral on the kernel suite
  (interleaved A/B geomean 0.999×).
- x86-64 FP codegen deep-dive (raytracer vs clang −O3 under Rosetta,
  1.89× → 1.68×): disassembling both compilers showed the earlier
  "clang vectorizes the FP loops" hypothesis was wrong — clang −O2/−O3
  emit only 13 packed-double ops for the whole raytracer. The gap was
  instruction count in the FP body, and three fixes closed part of it:
  (1) `DSP_FMADD` expanded through fixed scratch xmm0 plus a copy (4 ins,
  FMSUB 5); it now computes in the result's home register, including the
  commutative reverse-mul form when a dying `in1` owns the destination
  (2–3 ins, bit-identical output). (2) Call argument bundles that fell
  back to stack staging on any source/destination conflict are now a
  Kahn-ordered direct parallel move (pixel-loop `shade` call: 20 → 9 ins).
  (3) FP argument-move cycles park the contested value in a stage slot
  instead of falling back to full staging. Combined: raytracer x64
  7.67 → 6.86 ms at parity-verified bit-identical output, all other
  kernels neutral. The remaining ~1.5× is spill traffic (22 spill slots,
  142 reloads in the inlined `shade`) and clang's branchless
  `cmpltsd`+`andnpd` select forms — register allocation and if-conversion
  depth, not vectorization.

### Added

- **Switch dispatch decision tree**: `switch` statements with pairwise-disjoint
  case intervals now lower to a binary-search compare tree instead of a linear
  compare chain — O(log n) compares executed instead of O(n). Case constants
  are stored as coerced comparison keys (sign-bit biased for signed types, so
  sorting, dedup and overlap checks are plain unsigned 64-bit compares).
  Measured on a 200-case dense switch, 40M dispatches: **827 ms → 174 ms
  (4.8x)**. Overlapping intervals (and >4096 cases, which rewind to the token
  scan) keep the linear chain, preserving first-match-in-source-order
  semantics; identical duplicate constants drop to the earliest label. New
  suites: `tests/programs/28_switch_tree.c` (differential) and
  `tests/core/test_switch_dispatch.py` (fallback semantics clang cannot compile).
- **Universal bulk block memory** (`OP_MEM_BLOCK`): `emit_struct_copy` and
  `emit_zero_stack_bytes` now emit one block node above a 64-byte threshold on
  ARM64, x86-64 and RV64 (the op previously existed only on the ARM64 object
  pipeline). Backends lower it to a register loop — ARM64 `ldp/stp` x0..x4,
  RV64 `ld/sd` over a0..a2, x64 `rep movsq`/`stosq` with the clobbered
  pointer/count registers saved around the block — so bulk zero/copy costs
  one IR node and ~100 B of code instead of one node pair per 8 bytes.
  `int a[140000] = {0}` went from a hard "netlist node overflow" to 132 B of
  code; a 400 KB zeroed local went from 733,944 B / 50,025 nodes to 188 B / 25
  nodes. Copies of ≤ 64 bytes stay unrolled so load-CSE and store-to-load
  forwarding keep working. wasm, Verilog and GPU targets keep the per-element
  form. New suites: `tests/programs/29_bulk_memory.c` (differential) and
  `tests/core/test_bulk_mem.py` (node-budget + code-size bounds).
- **Experimental** `--gpu=cuda|hip|metal` targets: emit PTX, HIP C or MSL from
  the netlist and launch it in-process via lazily `dlopen`ed vendor libraries
  (`cf_gpu_launch()`, `cf_hip_launch()`, `cf_metal_launch()`). Pure-C
  Objective-C bridge for Metal; MSL and HIP branches lower to a `switch (pc)`
  state machine. The HIP backend now supports device calls/recursion, indirect
  calls, SIMD, native FP64, device `malloc`, per-thread stack frames, batch and
  resident buffers, and persistent kernels; `hiprtc` compilation and live
  launches are validated on an AMD Raphael `gfx1036` iGPU. CUDA remains
  unverified without hardware. See `docs/gpu-targets.md`.
- HIP launcher: `dlopen` fallback across versioned `libamdhip64`/`libhiprtc`
  sonames, compile-log reporting, heap-sized code objects (no 4 KiB cap),
  source-hash module caching, correct `grid/block` launch geometry, and
  `CF_ROCM_LIB_DIR` / `CF_HIP_ARCH` overrides.
- `make bench-cpu-gpu-parallel-hip` and a four-way CPU / CPU-parallel / GPU /
  GPU-parallel matrix in `docs/gpu-targets.md`.
- `--grow-buffers` / `CF_GROW_BUFFERS=1` / `cf_set_buffer_growth(1)`: opt-in
  heap growth for source and preprocessor text. The compiler remains
  zero-`malloc` by default; oversized sources and headers are rejected with a
  diagnostic naming the opt-in flag instead of allocating.
- `--jobs N` / `CF_LINK_JOBS` for `--link`: translation units are compiled in
  forked workers writing into fixed slices of a MAP_SHARED JIT slab and data
  arena; the parent imports symbols and relocations in command-line order, so
  linked programs behave exactly like the sequential linker. Any slice, table or
  worker failure falls back to the sequential path. Chosen automatically for
  links of 8+ TUs and 512 KB+ of source; `--jobs 1` is the old path.
  Doom's 82 TUs link in 71 ms at 4 workers vs 158 ms sequentially on this host.
  Design and measurements: `docs/compile-parallelism.md`.
- `make test-par` / `tools/run_suites.py`: run the independent test suites
  concurrently (3-4x faster wall clock; `tests/differential/run_tests.py --jobs N` alone took
  the ARM64+x86-64 differential matrix from 12.4 s to 2.4 s).
- `tools/golden.py` (`make golden`, `make golden-check`): freeze and diff
  netlist, `--stats`, Verilog and wasm output for the whole corpus, so compiler
  changes can prove they did not alter generated code.
- `bench/compile_stages.py`, `CF_OPT_TRACE` per-pass timing (alongside the
  existing `CF_LINK_TRACE`) and `tools/doom_triage.py --jobs` for compile-time
  work.
- `tests/linker/test_link_parallel.py`: serial/parallel output equality, repeatability,
  and the data-slice, relocation-table and broken-TU fallbacks.
- `tools/doom_link.py` now applies the two throwaway source fixes that current
  doomgeneric HEAD needs (bitfields in `i_video.h`, a quoted system include), so
  `make doom-link` works on a fresh clone; `--no-shim` keeps the raw tree. The
  shim logic is shared with `tools/doom_graph.py`.

### Changed

- Source and preprocessor text live in static buffers again (1 MiB source,
  4 MiB preprocessed, 16 KiB scratch slices); the heap-growth path from the
  buffer-borrowing work is now behind `--grow-buffers`. Generated code is
  unchanged in either mode, and the default restores the zero-`malloc`
  architecture promised in 1.0.0.
- `pass_dce()` is an exact worklist over the same least fixed point instead of
  rescanning each core once per fixed-point round. Netlist, code and Verilog are
  unchanged; opt time on the largest single TU fell ~10-13%.
- `inline_into_core()` counts the caller's live integer Flip-Flops once per
  caller instead of once per candidate call site.
- Virtual `<unistd.h>`/`<sys/wait.h>` now declare `fork`, `dup2`, `_exit`,
  `waitpid` and `pid_t` for a self-hosted compiler.

## [1.0.0] - 2026-11-30

First public release.

### Added

- Quad-target C99 compiler and in-process JIT for ARM64, x86-64, RV64
  (RV64IMAFD with optional `--zbb`) and wasm32, in one zero-dependency binary.
- FPGA-HLS style pipeline with a flat 16-byte netlist, zero `malloc` in the
  compiler, static capacity limits and clear diagnostics.
- Optimizer, exact-CFG interval-coloring PnR, and target backends with
  branchless MUX, DSP fusion, SIMD auto-vectorization, LICM and DCE.
- Verilog-2001 RTL emitter (`--verilog`), bare-metal kernels for ARM64 EL1,
  x86-64 Long Mode and RV64 M-Mode (`--bare-metal`).
- Automatic loop parallelization (`--parallel`) on hosted ARM64 and x86-64, and
  spatial unroll for RTL.
- Embeddable `libcfabric` C ABI, virtual libc headers backed by `dlsym`, and
  `--link` multi-translation-unit mode.
- Differential test suite: 27 programs against `clang -O2` on the host and
  Wasm, a 24-kernel RV64 bare-metal suite under QEMU, 13 blargg Game Boy ROMs,
  dmg-acid2, and a random fuzzer.
- TIGR rasteriser, Graham's 1987 Juggler raytracer, Game Boy (native, Wasm and
  browser) and Doom (82 translation units) demos.
- `make test-portable` for Linux/CI and a Linux portability gate in CI
  (clang `-Werror` build, native + Wasm differential, gcc smoke build).
- `make install` with `PREFIX`/`DESTDIR` and a `cfabric.pc` pkg-config file.
- `--version`.

### Fixed

- x86-64 `OP_MUX_CMP_IMM` lost the true value when it and the destination were
  both assigned RAX (a spilled constant), so `n < 252 ? 3 : 0` could always
  produce 0. This skipped every Game Boy scanline render on x86-64; the state
  hash still matched because the framebuffer is not hashed. Regression:
  `tests/programs/27_mux_cmp_imm_alias.c`.
- x86-64 prologue parameter marshalling copied incoming arguments in order into
  PnR-assigned registers, so a destination could clobber a later parameter still
  in its SysV argument register (`path` in rdi overwrote `ny` in r8, giving the
  Juggler camera a garbage vertical resolution). Integer parameters are now
  staged before they are moved; the Game Boy and Juggler suites run in
  `make test-portable`.

### Known limitations

- The full `make test` matrix is macOS-only; Linux runs `make test-portable`.
- Windows is not a supported build host.
- RV64 bare-metal multi-hart parallelism is scaffolding only (region path
  livelocks); `--parallel` is gated off there.
- The supported C subset is documented in the README; bitfields, VLAs,
  compound literals, `__VA_ARGS__` and inline assembly are out of scope.
