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
setjmp frame chain, conversion operators, default member
initializers, placement new, quoted `#include` files, `#pragma
push_macro/pop_macro`, multi-dimensional array decay, GNU statement
expressions, RTTI (`typeid`/`dynamic_cast` via a typeinfo pointer in
each vtable header), partial and explicit template specialization,
and builtin `std::list`/`forward_list`/`set`/`map`/`pair`/
`initializer_list`/`bitset` plus a self-hosted `<algorithm>`/
`<utility>`/`<functional>`/`<numeric>`/`<iterator>`/`<type_traits>`
prelude.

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
function/member pointers, rvalue references, VLAs, non-constant global
initializers, globals whose type has a constructor, and STL types
beyond iostream/vector. `cerr` currently shares the `printf` path (the
harness compares combined stdout+stderr).

Measured against the Fujitsu tree (sparse clone, `--census`: 7,901
sources, 7,114 reference outputs; `class` 30%, templates 15%, iostream
25% of files): shard `0000` passes 192/192, `0001` 93/93, `0002` 9/9,
`0004` 23/23; `0005` passes 43/52 (remaining: va_list, complex,
optimizer-bug cases), `0020` 49/161, `0019` 8/108. Shards `0009`–
`0011` are entirely OpenMP-marked and skipped by the runner.
`std::array<T, N>`, reverse iterators, and user function/class
templates (monomorphized by AST cloning with explicit and deduced
arguments, including out-of-line member functions of class templates)
are supported; explicit/member template specializations are not yet.
`std::array` and reverse iterators are builtin synthetic types
alongside `std::vector<T>`.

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
