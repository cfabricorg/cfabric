# C++ frontend

For frontend-development checks, `./cfabric --check-only file.cpp` or
`cfpkg check --diag-format=jsonl --stop-after=check` stops after frontend
validation before backend code generation; `--stop-after=parse` stops after
the C++ parser. `--filter-file`/`--filter-unit` can skip nonmatching C++
translation units before parsing, and `--trace-unit`/`--probe-unit`/`--probe-file`
emit opt-in stage events. See [`frontend-development.md`](frontend-development.md)
for the shared stage/diagnostic contract (including the still-pending split of
C++ semantic validation from IR lowering), the
[`frontend-debugging-cookbook.md`](frontend-debugging-cookbook.md) for practical
filtering/trace recipes, and current C++ limitations.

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

Implemented today (manual chapters 1–9 surface, plus the first
post-manual slice): types and operators, `cout`/`cin` chains (incl.
`endl`), control flow, functions with overloading and default arguments,
arrays and `char[]` strings, pointers, references,
`enum`/`union`/`struct` data, `new`/`delete`, namespaces, macros, and C
library calls (`printf`, `strlen`, `malloc`, …) by name. Basic class
support follows the same data model: member functions (in-class and
out-of-line, `this`, unqualified member access), constructors with
member-initializer lists invoked at declaration and `new`, and
single-level inheritance by field flattening, vtables with virtual
dispatch (including virtual destructors and `delete` through a base
pointer; secondary bases of multiple inheritance call directly), and
exceptions.
`make test-cpp` runs the differential suite (`tests/frontends/cpp/`).
`make test-cpp-matrix` runs the cross-compiler matrix
(`tests/frontends/cpp/test_cpp_matrix.py`): every case and program below
on CFabric JIT/exe/no-opt against the g++/clang++ `-O0`/`-O2` consensus
(host disagreements are quarantined, only CFabric mismatches fail).
`--perf` prints a compact per-program table (compile/run/size for
CFabric JIT vs g++ -O2 vs clang++ -O2, row winners highlighted);
`--json` dumps full per-backend metrics. The big-example tier is
`examples/cpp/` — faithful C++ ports of the single-file C examples
(`raytracer`, `sudoku`, `sudoku_dlx`, `sort_merge`, `sort_quick`,
`rule110`, `corewar` with `warriors/`), byte-identical output to the
C originals. Current matrix state: 71/71 examples pass on every
backend.

`std::vector<T>` is a builtin synthetic type (data/size/capacity) with
the common operations — `push_back`, `emplace_back`/`emplace`, `insert`,
`erase`, `assign`, `resize`, `reserve`, `clear`, `swap`, `size`,
`capacity`, `data`, `begin`/`end` (iterators are element pointers),
`operator[]`, `at`, `front`/`back` — plus range-for over vectors and
arrays. Known optimizer workaround: cores that use vectors are marked
`label_addresses` (local-rewrites-only) because the `const_and_sr`
optimizer pass miscompiles the loop-carried pattern our vector lowering
emits (correct under `CF_NO_OPT=1`; isolated with `CF_SKIP_PASS=const_and_sr`).
Remove the workaround once that pass is fixed.

Namespaces are a first-class scope tree (nested/reopened/anonymous/
inline namespaces, aliases, recorded using-directives/declarations,
ADL), with Itanium-subset symbol naming verified against host objects.
The class data model already records access specifiers, base-class
graph, friends, virtual/static/operator member functions, and
destructor/bit flags for the phases that will enforce them.

Also supported: RAII destructors (scope exit, return, break/continue,
exception unwind), static data members, exceptions via a runtime
setjmp frame chain (including `std::exception_ptr`), conversion
operators, default member initializers, placement new, quoted
`#include` files, `#pragma push_macro/pop_macro`, multi-dimensional
array decay, GNU statement expressions, RTTI
(`typeid`/`dynamic_cast` via a typeinfo pointer in each vtable
header), partial/explicit template specialization (class, function
and variable templates, including member and nested templates),
lambdas (captures, generic lambdas, captureless-to-function-pointer
conversion), `decltype`/`decltype(auto)` and plain-`auto` deduction,
CTAD with deduction guides, structured bindings, fold expressions,
inheriting constructors, `alignof`, `__has_include`, digit
separators and hex-float literals, and dynamic initialization of
globals with user-defined constructors (in order, via a generated
init core; on ELF x86-64 also through `.init_array`).

Builtin synthetic containers: `vector`, `array`, `string`/`basic_string`,
`list`, `forward_list`, `splice`/`merge`, sorted `set`/`map`, the
`unordered_*` and multi variants (array-backed, with node handles),
`deque`, `queue`, `stack`, `priority_queue`, `pair`, `tuple`
(including `tie`, `tuple_cat`, `get<I>`/`get<T>`), `initializer_list`,
`bitset`, `valarray`, `complex`, `type_index`, and `std::regex`/
`match_results`/`sub_match` over the host POSIX regex engine.
Smart pointers (`shared_ptr`/`weak_ptr`/`unique_ptr` with control
blocks and deleters), `std::function`/`packaged_task` (type-erased
functor storage with generated invoker thunks), `std::bind`,
`std::mem_fn`, `std::reference_wrapper`, insert/istream/ostream
iterators, and `std::move_iterator` are builtin types. Iostreams
include `stringstream` family with `rdbuf()` redirection of
`cout`/`cerr`/`cin`. Self-hosted preludes (transcribed algorithms,
bit-exact where tested): `<algorithm>`, `<utility>`, `<functional>`,
`<numeric>`, `<iterator>`, `<type_traits>` (the full negation/
trait computation family plus `common_type`/`decay`-adjacent
makers), `<memory>`, `<limits>` (full `numeric_limits` table),
`<random>` (all engines and distributions, stream serialization),
`<chrono>`, `<atomic>`, `<mutex>`, `<condition_variable>`,
`<future>` (`promise`/`future`/`shared_future`), `<thread>`
(synchronous stub: the callable runs inline at construction),
`<exception>`, `<stdexcept>`, `<system_error>`, `<cmath>`,
`<cstddef>`/`<new>`, `<locale>` (global-locale state),
`<sstream>`/`<ios>`/`<streambuf>`, `<regex>`, and the C headers.

Not yet (fail closed, by design):
virtual dispatch through secondary bases of multiple inheritance,
member pointers to runtime-valued targets (compile-time
member-pointer values — the common `&Class::member` forms — work,
including builtin vector/array methods), struct by-value parameters/returns across the external
(host) ABI (internally they use a hidden out-slot/copy-in convention
and are not inlined until the IR inliner handles that convention;
reference returns and temporary materialization for reference
parameters are supported; operator overloading is dispatched for
member and free functions, including `[]`, `()`, unary/postfix inc/dec,
compound assignment, and stream `<<`/`>>` through user operators),
dependent base classes and variadic base packs, partial
specializations headed by template-template parameters, the
detection-idiom forms of SFINAE, true multithreading (the `thread`/
`mutex`/`condition_variable` support is a synchronous stub),
`fstream` file operations, `thread_local` storage (accepted,
currently ordinary storage), VLAs, by-value struct passing to C
functions (struct-*pointer* arguments to externs such as `free`/
`memset` work), and `stderr`/`stdout`/`stdin` as extern variables
(declared-only variables have no resolution mechanism yet; `cerr`
output shares the `printf` path and the harness compares combined
stdout+stderr). Hosted dynamic global initialization via
`.init_array` is implemented for ELF x86-64 only.

Measured against the Fujitsu tree (sparse clone, `--census`: 7,901
sources, 7,114 reference outputs; `class` 30%, templates 15%, iostream
25% of files): shard `0000` passes 192/192, `0001` 93/93, `0002` 9/9,
`0004` 23/23; `0005` passes 43/52 (remaining: va_list, complex,
optimizer-bug cases), `0020` 49/161, `0019` 8/108; the larger shards
`0018` (iostream/STL types) pass ~637/822 and `0023` (templates)
~652/719. Shards `0009`–`0011` are entirely OpenMP-marked and
skipped by the runner. `std::array<T, N>`, reverse iterators, and
user function/class templates (monomorphized by AST cloning with
explicit and deduced arguments, including out-of-line member
functions of class templates and partial/explicit specializations)
are supported. `std::array` and reverse iterators are builtin
synthetic types alongside `std::vector<T>`.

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
make test-cpp-matrix                                             # CFabric vs g++/clang++ matrix
python3 tests/frontends/cpp/test_cpp_matrix.py --only ex: --perf --jobs 4
```

`--only <shard>` restricts to one directory, `--refresh` updates the clone
(`CF_COMPILER_TEST_SUITE_DIR` overrides its location).

Optimizer note: PnR now allocates `OP_FCMP`/`OP_FTOI`/`OP_FTOU` result
wires from the integer register pool. These ops carry `FLAG_FLOAT` for
their FP operands but produce integer results; assigning them FP
registers made the x64 emitter alias the FP-encoded register number
onto a GPR (xmm13 → r13), clobbering pinned flop homes — the root cause
of the long-standing raytracer segfault under full optimization
(correct at `CF_NO_OPT=1`, crash with the floor-branch + in-loop `sqrt`
pattern). The frontend `label_addresses` dodge for extern+global cores
was removed once the root cause landed; raytracer now runs fully
optimized (checksum matches the hosts on all backends). Known
remaining perf gaps vs g++ -O2 on such kernels: `sqrt` lowers to a
libm call instead of inline `sqrtsd`, and cross-call FP flops spill to
frame slots on SysV x86-64 (no callee-saved XMM file).
