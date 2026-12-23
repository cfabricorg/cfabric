# Contributing to CFabric

Thanks for taking a look. CFabric is a small, deliberately zero-dependency
codebase; the most useful contributions are bug reports with a reduced C input
and fixes that come with a differential test.

## Before you start

- **Build:** a C99 compiler and `make`. The default build uses `cc`.
- **Warning gate:** `clang` (`make CC=clang check`).
- **Tests:** Python 3, and `clang` as the differential oracle.
- **Optional suites:** `qemu-system-riscv64` / `qemu-system-xtensa`
  (bare-metal), `llvm-mc` (RV64C encoders), the Espressif assembler (Xtensa
  encoders), Verilator (RTL lint), Node.js (Wasm), SDL2 (the TIGR window) and
  Chromium (Game Boy web). Missing optional tools are reported as skips, not
  failures; `make test-oracles` runs the encoder and QEMU suites together.

## Build and test

```sh
make                      # cfabric + libcfabric.so (or .dylib)
make CC=clang check       # rebuild clean with -Werror

# Linux / CI subset (native differential + portable suites):
make test-portable

# Full macOS matrix (TIGR/Juggler Cocoa hosts, --link, va_list, Rosetta x64,
# QEMU, Verilator, Game Boy, Wasm, fuzz):
make test

# Optional encoder/QEMU oracles (skips tools that are not installed):
make test-oracles

# The same suites, run concurrently (independent processes, own temp dirs):
make test-par
```

Test suites live under `tests/frontends/`, `tests/backends/`, `tests/core/`,
`tests/linker/`, and `tests/integration/`, with fixtures alongside their
suites. `tests/differential/` holds the shared differential runner, which uses
the corpus in `tests/programs/`. Fuzzers live under `tests/fuzz/`.

For external C conformance, `make test-c-testsuite` clones
[c-testsuite](https://github.com/c-testsuite/c-testsuite) into `build/c-testsuite`
and runs its `single-exec` suite (currently 220/220 on ARM64; needs `git` and
network on first run). See [`docs/c-testsuite.md`](docs/c-testsuite.md) for what
the suite covers, what it fixed, and manual-run instructions.

`make test-compiler-test-suite` clones the
[Fujitsu compiler-test-suite](https://github.com/fujitsu/compiler-test-suite)
into `build/compiler-test-suite` and runs its C tests (OpenMP and `_Complex`
skipped by default; needs `git` and network on first run). See
[`docs/compiler-test-suite.md`](docs/compiler-test-suite.md) for its current
coverage, limitations, and manual-run instructions.

A change is ready when `make CC=clang check` is clean and the relevant suite
passes. If you touched code generation, also run the differential suite:

```sh
python3 tests/differential/run_tests.py
python3 tests/differential/run_tests.py --wasm
```

### Proving that generated code did not change

`make golden` freezes the netlist, `--stats`, Verilog and wasm output of the
whole corpus in `.golden.txt` (outside `build/`, because `make check` wipes
that directory). After a change that should be behaviour-preserving:

```sh
make golden-check          # must print "identical"
python3 tests/linker/test_link_parallel.py   # serial vs parallel --link, and fallbacks
```

The baseline is a local artefact and is git-ignored. `--disasm` is not part of
it: emitted bytes embed the randomised JIT slab address.

### Measuring the compiler itself

```sh
CF_LINK_TRACE=1 ./cfabric --emit-only examples/c/gameboy/gb_cli.c   # stages
CF_OPT_TRACE=1  ./cfabric --emit-only examples/c/gameboy/gb_cli.c   # optimizer passes
python3 bench/compile_stages.py examples/c/gameboy/gb_cli.c --reps 20
```

See [`docs/compile-parallelism.md`](docs/compile-parallelism.md) for what the
numbers mean and for the parallel `--link` design.

## What makes a good change

- **Show the failure first.** A miscompile should come with the smallest C file
  that reproduces it and the clang-compiled result it should match.
- **Prefer a differential test.** `tests/programs/` is diffed against
  `clang -O2`; new language features usually belong there.
- **Keep the design constraints.** C99, no new runtime dependencies, no
  `malloc` in the compiler pipeline (static tables in `g_cf`), one binary for
  every target.
- **Diagnose, don't truncate.** Capacity limits should produce a clear
  `cf_die()` message, not silent wrong code.
- **Keep platforms honest.** Linux paths are exercised by CI; if something is
  macOS-only, make it skip cleanly rather than fail.

## Style

The codebase is warning-clean under `-Wall -Wextra -Werror` with clang. Match
the surrounding style: C99 declarations, `static` helpers, explicit bounds, and
comments that explain *why* a non-obvious guard exists. Avoid drive-by
reformatting; keep diffs reviewable.

Commit messages use a short subsystem prefix and a sentence describing the
failure fixed, for example:

```
synth: struct-valued ternary no longer crashes the compiler
ci: run the parallel gate on Linux too
```

## Third-party code and licensing

Contributions are accepted under the repository's MIT license. Vendored code
must have a compatible license and an attribution note (see
`examples/c/tigr/README.md`, `examples/c/juggler/README.md` and
`examples/c/gameboy/roms/README.md`). Do **not** vendor ROMs, game data or other
artifacts whose license is unclear.

## Reporting bugs

Use the issue template and include:

- the command you ran and the C source (or a reduced version),
- expected vs actual output,
- `cfabric --version`, `uname -a`, host architecture,
- the target (`--arch=...`) and any flags such as `--parallel` or `--verilog`.

Security-sensitive reports should follow [`SECURITY.md`](SECURITY.md) instead of
opening a public issue.
