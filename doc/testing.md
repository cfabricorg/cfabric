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
```

## Where to read next

- Compiler internals: [`architecture.md`](../docs/architecture.md)
- Parallelism: [`parallelism.md`](../docs/parallelism.md), [`compile-parallelism.md`](../docs/compile-parallelism.md)
- Copy & patch: [`copy-and-patch.md`](../docs/copy-and-patch.md)
- External C conformance suites: [`c-testsuite.md`](../docs/c-testsuite.md),
  [`compiler-test-suite.md`](../docs/compiler-test-suite.md)
- VM runtimes: [`bsd-vm.md`](../docs/bsd-vm.md), [`elf-vm.md`](../docs/elf-vm.md)
