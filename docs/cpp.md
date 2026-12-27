# C++ frontend

CFabric's C++ frontend (`--lang=cpp`, `.cpp/.cc/.cxx`) is a **direct
netlist-IR** frontend in `src/frontend/cpp/` (own lexer, parser and semantic
lowering to `src/ir/cfabric_ir.h`, following the Rust/Vala precedents) — it
does not transpile to C99 and does not link `libstdc++`. The standard library
surface is a self-hosted mini-STL: iostream output/input is lowered to
formatted runtime calls, and containers/algorithms are added incrementally
as the test-suite census demands.

## Scope and sequencing

Development is driven top-down by the nine-chapter manual
(`manualC++Public.txt`, 2006) — its surface is C plus `bool`, references,
`new`/`delete`, `cin`/`cout` and function overloading; the manual
explicitly **excludes `class`**, so OOP arrives from the test suite, not the
manual:

1. Program skeleton, types/operators; `<iostream>` (`cout`/`cin`/`endl`).
2. Control flow; functions, prototypes, overloading, default arguments.
3. Arrays/strings, pointers, references (lowered as pointers).
4. `enum`/`union`/`struct`, `new`/`delete`, file I/O, C stdlib calls.
5. Beyond the manual, in census order: `class` (ctors, members, `this`),
   operator overloading, namespaces, inheritance/virtuals, templates
   (monomorphisation), exceptions, and the `cxx17/cxx20/cxx23` shards.

Anything outside the implemented subset fails with a diagnostic naming the
construct rather than emitting wrong code.

## Status

Implemented today (manual chapters 1–9 surface): types and operators,
`cout`/`cin` chains (incl. `endl`), control flow, functions with
overloading and default arguments, arrays and `char[]` strings, pointers,
references, `enum`/`union`/`struct` data, `new`/`delete`, namespaces,
macros, and C library calls (`printf`, `strlen`, `malloc`, …) by name.
`make test-cpp` runs the differential suite (`tests/frontends/cpp/`).

Not yet (fail closed, by design): member functions and constructors,
templates/classes, exceptions, struct by-value parameters/returns,
function pointers, rvalue references, VLAs, non-constant global
initializers, and STL types beyond iostream. `cerr` currently shares the
`printf` path (the harness compares combined stdout+stderr).

Measured against the Fujitsu tree (sparse clone, `--census`: 7,901
sources, 7,114 reference outputs; `class` 30%, templates 15%, iostream
25% of files): shard `0005` passes 9/52, `0004` 2/23; `0000`/`0001` are
0% — their tests are dominated by member functions and `std::vector`,
the next phases above. Shards `0009`–`0011` are entirely OpenMP-marked
and skipped by the runner.

## Measurement

The [Fujitsu compiler-test-suite](https://github.com/fujitsu/compiler-test-suite)
C++ tree (`0000`–`0053`, `cxx17`, `cxx20`, `cxx23`) is run with a runner
cloned from the C one; each test's `reference_output` is the expected
combined stdout+stderr plus a final `exit N` line.

```sh
make test-compiler-test-suite-cpp                                # full run (clones on first use)
python3 tests/external/compiler-test-suite-cpp/run.py --census   # feature census, no compiling
python3 tests/external/compiler-test-suite-cpp/run.py --only 0000 --limit-per-dir 20
make test-cpp                                                    # local differential suite
```

`--only <shard>` restricts to one directory, `--refresh` updates the clone
(`CF_COMPILER_TEST_SUITE_DIR` overrides its location).
