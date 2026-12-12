# Article outline — CFabric

Working title: **“A 300 KB C99 compiler that JITs ARM64, x86-64, RISC-V and
WebAssembly — and runs Doom”**

Alternative titles:

- “Compiling C into FPGA-style circuits, then into machine code”
- “What I learned writing a quad-target C99 JIT in three days”
- “No LLVM, no libc headers, no dependencies: a tiny compiler for real programs”

## Pitch

CFabric is a zero-dependency C99 compiler and in-process JIT. It lowers C into
a flat 16-byte netlist (the same shape as an FPGA HLS tool), optimises and
place-and-routes it, then emits ARM64, x86-64, RV64, wasm32 or Verilog. One
binary covers every target; the compiler itself is ~300 KB stripped. It runs
Game Boy, TIGR, a 1987 raytracer and Doom, and lands within ~5% of Clang `-O3`
on the benchmark suite while compiling 100–400× faster.

## Audience

Compiler-curious engineers, retro-computing and FPGA people, and anyone who
likes small self-contained systems. Assumes comfort with C and basic assembly;
no LLVM knowledge required.

## Structure

1. **The hook** — one binary, four ISAs, no dependencies, runs Doom. Show the
   hero image and the size/compile-time numbers.
2. **What it is (and is not)** — a synthesizing compiler, not a general-purpose
   production toolchain: documented C99 subset, virtual libc headers, no
   Windows x64 cross-target (PE32+/COFF), hosted JIT only for the host ISA.
3. **The pipeline** — lexer/preprocessor → netlist synthesis → optimizer →
   interval-coloring PnR → per-ISA emitters. Link `docs/architecture.md`; include
   the mermaid diagram as a figure.
4. **Why a netlist?** — zero `malloc`, static capacity limits, one IR for
   machine code and Verilog, and how copy-and-patch relates (`docs/copy-and-patch.md`).
5. **The results** — benchmark chart, ARM64/x86-64/RV64 tables, compile latency,
   binary size. Be explicit that these are one Apple M1 machine and that RV64 is
   QEMU instruction counts, not wall time.
6. **Real programs** — Game Boy (13 blargg ROMs + dmg-acid2 + Libbet), Juggler,
   TIGR, Doom (82 TUs). Include screenshots and the “what broke” stories.
7. **Two bugs worth a section each**
   - **`OP_MUX_CMP_IMM` and the Game Boy framebuffer**: a spilled `?:` constant
     and the destination both landed in RAX; `cmov rax, rax` made every scanline
     render return 0. State hashes still matched, which is why it hid.
   - **Argument marshalling in the x86-64 prologue**: `path` (rdi) was copied
     into r8 before `ny` (also r8) had been read, so the Juggler camera had a
     garbage vertical resolution; every ray missed. Fix: stage all integer
     parameters before moving them to PnR-assigned registers.
   Both were found by running real programs and by adding those programs to the
   Linux gate.
8. **Parallelism** — `--parallel` outlines data-parallel loops and drives them
   with pthreads; same output as serial; RTL gets spatial unroll instead.
9. **Portability and testing** — macOS full matrix, Linux portability gate
   (`make test-portable`), differential suite against Clang, fuzzing, QEMU.
   Honest limitations: full demo matrix is macOS ARM64; Linux x86-64 runs the
   compiler and portable suites; RV64 bare-metal multi-hart is scaffolded but
   blocked; Windows x64 is a cross-compilation target, not a supported host.
10. **Try it** — `make`, `./cfabric examples/c/raytracer.c`, `make test-portable`,
    `make demo-gameboy-web-serve`; link the release tag.
11. **What’s next** — RV64 native Linux, RTL memory arbitration, more C99
    (VLAs, `_Complex`), and a broader fuzz
    corpus.

## Claims → evidence

| Claim | Evidence |
| :--- | :--- |
| ~300 KB Linux / ~391 KB macOS stripped `-Os` | `make size`; README |
| 3.6 ms to compile 31 sources vs 28.3 ms TCC / 70.4 ms Clang | `docs/performance.md` §3 |
| Within 5–9% of Clang `-O3` (geomean, 9 kernels) | `docs/performance.md` §1–2; `make bench` |
| RV64 within 1.18× of Clang `-O2` on instructions retired | `docs/performance.md` §4; `make bench-rv64` |
| 32-program differential suite on host + Wasm | `tests/differential/run_tests.py`, `--wasm` |
| Game Boy: 13/13 CPU/timing, 12/12 sound, acid2 pixel-exact | `tests/integration/gameboy/test_gameboy.py` |
| Doom: 80/80 TUs compile, 82 link, plays | `docs/doom.md`; `make doom-progress doom-link` |
| Parallel output is deterministic and serial-identical | `tests/core/test_parallel.py`; `docs/parallelism.md` |

## Media inventory

Committed in `docs/images/`:

- `hero.png` — Game Boy, Juggler and TIGR side by side (article lead image).
- `libbet.png` — Game Boy gameplay frame.
- `acid2.png` — dmg-acid2 conformance frame.
- `juggler.png` — 1987 Juggler render from CFabric.
- `tigr.png` — TIGR rasteriser output.
- `benchmark.svg` — compile latency and runtime normalized to Clang `-O3`.

Optional additions for the article (not in the repo):

- A short screen recording of the Game Boy web demo or the Juggler orbit.
- A Doom frame, generated locally from a user-supplied shareware IWAD
  (`make doom-wad && make doom-run DOOM_SRC=...`); the WAD is not redistributed.
- A pipeline diagram exported from the mermaid block in `docs/architecture.md`.

## Caveats to state explicitly

- Benchmarks are one Apple M1 machine; RV64 numbers are QEMU instruction counts.
- The full `make test` matrix is macOS-only; Linux uses `make test-portable`.
- Windows is not a supported build host; Windows x64 is an output target.
- The C subset is documented; VLAs, `_Complex` and general inline assembly are out of scope. Bit-fields, compound literals and
  `__VA_ARGS__` are supported.
- RV64 bare-metal multi-hart parallelism is scaffolding only (region path
  livelocks); `--parallel` is gated off there.

## Launch checklist

- [ ] Final public repository URL in README badges, article links and release.
- [ ] `make CC=clang check` and `make test-portable` green on a clean clone.
- [ ] Tag `v1.0.0`; release workflow attaches Linux/macOS tarballs + sha256.
- [ ] `VERSION`, `include/cfabric.h` and the tag agree (`cfabric --version`).
- [ ] README images render on the hosting platform; links checked.
- [ ] Security/conduct/contributing files present and linked.
- [ ] Article proofread against `docs/performance.md`; no stale counts or sizes.
- [ ] Post-launch: watch issues, pin a roadmap, thank the test-ROM and
      third-party authors named in the vendored READMEs.
