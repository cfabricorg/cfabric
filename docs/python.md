# Python Frontend (Direct IR) & `cfpkg` Integration

CFabric includes a dedicated direct-IR Python frontend (`src/frontend/python/`)
that compiles Python AST directly into CFabric's flat 16-byte netlist IR with
**zero C transpilation**.

> The legacy MicroPython HLS translator remains available via
> `--lang=micropython` and is automatically used when `.py` is compiled with
> `--verilog`.

## Reusable CORE Runtime Groups

To make implementing dynamic languages easier across CFabric, this work adds
three language-agnostic CORE capability groups alongside `gc`, `map`, `str`,
`ic`, and `fiber`:

- `cfrt_exc_*` (`src/runtime/exc/exc_core.{h,c}`): reusable exception frame
  stack with unwind and GC shadow-root restore hooks.
- `cfrt_vec_*` (`src/runtime/vec/vec_core.c`): reusable dynamic 64-bit value
  vector with negative-index slicing (`cfrt_vec_slice`).
- `cfrt_intern_*` (`src/runtime/str/intern_core.c`): reusable string interning
  table returning canonical NUL-terminated pointers.
- `cfrt_cell_*`, `cfrt_closure_*`, `cfrt_class_*`, `cfrt_obj_*`
  (`src/runtime/obj/obj_core.{h,c}`): reusable closure cells, closure records,
  single-inheritance class descriptors, and object instances.

Inspect them with `./cfabric --rt-list`.

## Current Direct-IR Subset

- Indentation-aware lexer (`INDENT`, `DEDENT`, `NEWLINE`, implicit line joining)
- Integer, boolean, `None`, and string literals (with escapes)
- Arithmetic (`+`, `-`, `*`, `//`, `/`, `%`), unary (`-`, `+`, `~`), bitwise
  (`&`, `|`, `^`, `<<`, `>>`), comparisons, short-circuit `and`/`or`/`not`,
  and ternary expressions (`a if c else b`)
- Functions (`def`), recursion, optional type annotations, `return`
- Control flow: `if`/`elif`/`else`, `while`, `for i in range(...)`, `break`,
  `continue`, `pass`
- `print(...)`, `abs()`, `int()`, `bool()`, `assert cond[, msg]`
- Static `if __name__ == "__main__":` handling
- Cross-module imports (`import mod [as alias]`, `from mod import sym [as alias]`)
- Closures: nested `def`, `nonlocal`, `lambda`, default parameters (via `cfrt_cell_*` + `cfrt_closure_*` + `OP_CALL_IND`)
- Classes: `class Name(Base):`, `__init__`, `self`, methods, `super()`, `isinstance()`, `__len__` (via `cfrt_class_*` + `cfrt_obj_*`)
- Lists: `[a, b, c]`, `.append()`, `.pop()`, `.reverse()`, `.clear()`, `.extend()`, `len()`, indexing (incl. negative), index assignment, slicing (via `cfrt_vec_*`)
- Dicts & sets: `{k: v}`, `{a, b}`, `d[k]`, `d[k] = v`, `.get()`, `len()`, `in` / `not in`, `for k in d:` (via reusable `cfrt_dict_*`)
- Tuple unpacking (`a, b = 1, 2`, `a, b = b, a`) and list comprehensions (`[x * x for x in range(6) if x % 2 == 0]`)
- Native `f64` floats & built-in `math`: `import math [as m]`, `from math import ...` (`pi`, `e`, `tau`, `inf`, `nan`, `sqrt`, `fabs`, `floor`, `ceil`, `trunc`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `sinh`, `cosh`, `tanh`, `exp`, `log`, `log10`, `log2`, `pow`, `atan2`, `hypot`, `fmod`), true `/` vs floor `//`, `float()`, `int()`, `abs()`
- Generators: `yield`, `next()`, `for x in gen()` (via `cfrt_fiber_*` cooperative fibers)
- `--py-pkg-graph <file>` for `cfpkg` dependency graphs
- `--py-test` for discovering and running top-level `test_*()` functions

## `cfpkg` Workflow

```sh
# Create a binary package and a library dependency
cfpkg new --lang python --lib py_math
cfpkg new --lang python app
cd app
cfpkg add py_math --path ../py_math
cfpkg run
cfpkg tree
cfpkg test -p py_math

# Convert a PEP 621 pyproject.toml to cfabric.toml
cfpkg import-pyproject --dry-run pyproject.toml
```

A checked-in workspace lives at [`examples/cfpkg-python-demo`](../examples/cfpkg-python-demo).

## Verification

```sh
python3 tests/frontends/python/test_python.py
make test-cfpkg
```
