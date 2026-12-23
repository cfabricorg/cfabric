# Fujitsu compiler-test-suite

[fujitsu/compiler-test-suite](https://github.com/fujitsu/compiler-test-suite)
is a large C/C++/Fortran compiler test suite originally developed for the
Fujitsu compilers on Linux/AArch64 and released under the Apache-2.0 license
with LLVM exceptions. It uses the LLVM test-suite infrastructure (CMake, Ninja,
and `lit`).

Each test directory contains one or more C sources, a `reference_output` file,
and a `CMakeLists.txt`. A reference output contains the expected combined stdout
and stderr followed by a final `exit N` line. A test passes when the compiled
program exits with `N` and its combined output matches everything before that
line. Multi-source tests are linked into one executable; OpenMP tests are
guarded by the suite's `*_OPENMP` CMake options.

## How it improved the compiler

Running the C portion of the suite exposed several real code-generation bugs
and common C compatibility gaps:

- **Static locals as loop counters**: static/addressable locals were treated as
  unrollable induction variables, so a `for` loop updating a static local was
  synthesized as if the variable lived in a register.
- **SIMD vectorization across different element types**: `int` to `float` (and
  similar) copy loops were vectorized as raw bit copies instead of conversions.
- **Unsigned SIMD bounds**: chunk pre-loop limits computed as `bound - (lanes-1)`
  wrapped below zero for unsigned bounds smaller than one vector, reading/writing
  past the intended range.
- **K&R functions**: added old-style identifier-list parameters, parameter
  declarations between `)` and `{`, and no-prototype call semantics for empty
  `()` and K&R declarations.
- **Local mixed declarators**: block-scope declarations mixing function
  prototypes and objects (`int f(int), x;`).
- **Other C compatibility**: `auto`, aligned struct typedefs, non-static
  definitions after static function forward declarations, `<memory.h>`,
  `labs`, `ulong`/`uint`/`ushort`, `_Float16`/`__fp16` (approximated as
  `float`), `__GNUC__` compatibility macros, `_Pragma`, `#ident`,
  multi-character constants, unknown escape sequences, wide character constants
  in `#if`, and deeper conditional nesting.

## Status

The harness skips OpenMP tests (CFabric has no OpenMP front end) and, unless
`--include-complex` is given, tests using `_Complex`/`__complex__`. On the
last run:

- **20,371 / 21,167** non-OpenMP, non-complex executed tests passed (96.2%)
- **2,129** OpenMP tests skipped
- **6,093** `_Complex` tests skipped by default (they run with `--include-complex`)
- **280** compile-only sources skipped (the suite marks them with
  `llvm_singlesource_compile_only_file`)

Remaining failures include missing math declarations in virtual headers,
multi-dimensional VLAs, over-alignment beyond 16 bytes, very large static data
arenas, compile-option-dependent tests (`-ffast-math`, `-flto`, etc.), and
Linux/AArch64 reference outputs that differ from a macOS host. The runner
reports the exact failing tests rather than hiding them behind a pass claim.

### `_Complex`

`_Complex float`, `double` and `long double` are supported: arithmetic,
conversions, comparisons, `__real__`/`__imag__`, imaginary literals,
initializers, and a virtual `<complex.h>`. The Fujitsu compiler-test-suite C
tests and their reference outputs were the reference for this work: the
implementation was developed and checked against them. With `--complex-only`:

- **5,970** complex tests selected (compile-only sources are skipped)
- **5,852** passed
- **22** compile errors, all from pre-existing non-complex gaps (multi-
  dimensional/global VLAs, `sizeof` of a VLA, `typeof`, SSE intrinsics, GNU
  attributes, `<fenv.h>`)
- **10** exit mismatches (`#pragma weak` aliases, a variadic `va_arg` stress
  test)
- **8** output mismatches: two host/reference differences (the host compiler
  disagrees with the reference too) and six last-bit or signed-zero rounding
  differences in long double division, `cpow` and zero signs

A complex value is a two-field record internally, so passing `_Complex` by
value to code outside the image (for example system libm) does not yet follow
the platform ABI; the virtual `<complex.h>` implements its functions inline in
C instead of calling them.

## Running the suite

### One command

```sh
make
make test-compiler-test-suite
```

`test-compiler-test-suite` clones compiler-test-suite into
`build/compiler-test-suite` on first use, builds the test list, runs the tests
with parallel workers, and prints a summary plus failure examples. It requires
`git`, `python3`, and network access on the first run.

To refresh an existing clone and rerun:

```sh
python3 tests/external/compiler-test-suite/run.py --refresh
```

Useful options:

```sh
python3 tests/external/compiler-test-suite/run.py \
  --cfabric ./cfabric \
  --suite-dir build/compiler-test-suite \
  --jobs 8 \
  --max-failures 100
```

`CF_COMPILER_TEST_SUITE_DIR` can also select the clone directory. `_Complex`
tests are skipped by default; pass `--include-complex` to include them, or
`--complex-only` to run just the tests that use `_Complex`. The runner exits 0
only when every selected test passes.

### Manual run

For a single-source test:

```sh
./cfabric -o /tmp/test test.c
/tmp/test
# Compare combined stdout+stderr with the content before the final "exit N"
```

For a multi-source test directory:

```sh
./cfabric --link -o /tmp/test ./*.c
/tmp/test
```

The reference output's final line is the expected exit code; everything before
it is the expected combined stdout and stderr. The official upstream procedure
uses the LLVM test-suite's CMake/Ninja/lit flow and takes several hours and
~140 GB of build output; see the suite's `RUN.md` for that setup.
