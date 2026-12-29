# Testing & verification

```sh
make CC=clang check            # -Wall -Wextra -Werror build
make test-portable             # portable differential & regression suites
make test-par                  # full macOS matrix (concurrent)
make test-selfhost             # the compiler compiles its own sources
make test-bsd-vm               # optional: boot BSD ELF images under QEMU
make test-elf-vm               # optional: boot Linux ELF images under QEMU
make golden-check              # verify IR/Verilog/Wasm corpus unchanged
make test-c-testsuite          # optional external c-testsuite single-exec (needs network)
make test-compiler-test-suite    # optional external Fujitsu C suite (needs network)
python3 tests/backends/fpga/test_fpga_hls.py # C + Tier-1 Micro + Mimas V2 VGA HLS suite
python3 tests/backends/fpga/test_fpga_synth.py # Yosys synth_ice40 + nextpnr-ice40 --up5k

cfpkg task rust-harness        # all Rust/cfpkg harnesses including oracle comparisons
cfpkg task rust-feedback       # fast feedback gate: snapshots, proptest, rustc/Cargo oracles
cfpkg task rust-snap           # cfabric compile-fail diagnostic snapshots (insta)
cfpkg task rust-oracle         # cfabric vs rustc differential validation
cfpkg task cfpkg-oracle        # cfpkg vs Cargo package/feature/test comparison
cfpkg task cfpkg-snap          # cfpkg CLI/manifest snapshots (insta)
cfpkg task rust-harness-update # regenerate snapshots/goldenfiles locally
```

Cargo and rustc remain required validation tools: Cargo builds the harness crates
and acts as the package/build oracle, while rustc is the semantic oracle for
cfabric frontend comparisons. Oracle tasks print both tool versions before
running and fail clearly if either is missing.

## Rust test harness

`tools/rust-harness/` is a Cargo workspace of test-only crates driven through
cfpkg tasks. Each task first runs `depends = ["build"]` and passes the freshly
built `cfabric`/`cfpkg` through `CFABRIC`/`CFPKG`; Cargo is used only to build
the test crates that depend on crates.io packages. Artifacts stay under the
cfpkg profile directory (`CARGO_TARGET_DIR={out}/rust-harness`).

- `rust-snap` (`insta`): normalized compile-fail stderr for Rust diagnostics.
- `rust-inline` (`expect-test`): inline AST snapshot; set
  `CF_RUST_DUMP_AST=1` to print the parsed AST to stdout during compilation.
- `rust-proptest` (`proptest`): generated-program semantics, whitespace
  invariance, compilation determinism and clean type-error failure.
- `cfpkg-snap` (`insta`): `cfpkg run`/`test`/`metadata`/`tree`/`import` output
  and error snapshots.
- `cfpkg-proptest` (`proptest`): manifest metadata determinism and unknown
  feature rejection.
- `cfpkg-files` (`goldenfile`): generated `cfpkg.toml` from `import cargo`.

CI uses `INSTA_UPDATE=no`; commit updated snapshots after reviewing them with
`cargo insta review --manifest-path tools/rust-harness/Cargo.toml` (or inspect
the diff from `cfpkg task rust-harness-update`). `UPDATE_GOLDENFILES=1` (set by
`rust-harness-update`) regenerates golden files.

## Where to read next

- Compiler internals: [`architecture.md`](../docs/architecture.md)
- Parallelism: [`parallelism.md`](../docs/parallelism.md), [`compile-parallelism.md`](../docs/compile-parallelism.md)
- Copy & patch: [`copy-and-patch.md`](../docs/copy-and-patch.md)
- External C conformance suites: [`c-testsuite.md`](../docs/c-testsuite.md),
  [`compiler-test-suite.md`](../docs/compiler-test-suite.md)
- VM runtimes: [`bsd-vm.md`](../docs/bsd-vm.md), [`elf-vm.md`](../docs/elf-vm.md)
