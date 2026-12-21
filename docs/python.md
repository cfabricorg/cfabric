# Python Frontend (Direct IR) & `cfpkg` Integration

CFabric includes a dedicated direct-IR Python frontend (`src/frontend/python/`)
that compiles Python AST directly into CFabric's flat 16-byte netlist IR with
**zero C transpilation**.

> The legacy MicroPython HLS translator remains available via
> `--lang=micropython` and is automatically used when `.py` is compiled with
> `--verilog`.

## Reusable CORE Runtime Groups

Every generic runtime primitive added for Python lives in a reusable,
language-agnostic CORE capability group so future frontends (Lua, Ruby, JS,
PHP, Wren, V, Rust) can reuse it directly:

| Group | Source | Capabilities |
| :--- | :--- | :--- |
| `CF_RT_GROUP_EXC` | `src/runtime/exc/exc_core.{h,c}` | `cfrt_exc_*` (exception frame stack + unwind/GC-root hooks) |
| `CF_RT_GROUP_VEC` | `src/runtime/vec/vec_core.c` | `cfrt_vec_*` (dynamic 64-bit vector + slicing) |
| `CF_RT_GROUP_INTERN` | `src/runtime/str/intern_core.c` | `cfrt_intern_*` (string interning table) |
| `CF_RT_GROUP_OBJ` | `src/runtime/obj/obj_core.{h,c}` | `cfrt_cell_*`, `cfrt_closure_*`, `cfrt_class_*`, `cfrt_obj_*`, `cfrt_dict_*` |
| `CF_RT_GROUP_STROPS` | `src/runtime/str/str_ops_core.c` | `cfrt_so_*` (concat, repeat, slice, upper/lower, strip, replace, find, chr/ord) |
| `CF_RT_GROUP_RNG` | `src/runtime/rng/rng_core.c` | `cfrt_rng_*` (deterministic `xoshiro256**` PRNG) |
| `CF_RT_GROUP_HASH` | `src/runtime/crypto/sha256_core.c` | `cfrt_sha256_hex`, `cfrt_hex_encode` |
| `CF_RT_GROUP_RE` | `src/runtime/re/re_core.c` | `cfrt_re_match`, `cfrt_re_search` |
| `CF_RT_GROUP_JSON` | `src/runtime/json/json_core.c` | `cfrt_json_quote`, `cfrt_json_get_str`, `cfrt_json_get_i64` |

Inspect all registered capabilities with `./cfabric --rt-list`.

## Supported Language Features

- **Core**: indentation-aware lexer, ints, IEEE-754 `f64` floats, bools, `None`,
  strings, f-strings, arithmetic/bitwise/comparison/boolean/ternary operators,
  true `/` vs floor `//`, `if`/`elif`/`else`, `while`, `for ... in range(...)`,
  `for ... in <list|dict|gen>`, `break`, `continue`, `pass`, `assert`, `return`
- **Functions & Closures**: `def`, recursion, optional type hints, default
  arguments, nested `def`, `nonlocal`, `lambda`, cell boxes (`cfrt_cell_*` +
  `cfrt_closure_*` + `OP_CALL_IND`)
- **OOP & Dunders**: `class Name(Base):`, `__init__`, `self`, methods,
  `super()`, `isinstance()`, `__len__`, `__add__`, `__sub__`, `__mul__`,
  `__eq__`, `__lt__`
- **Generators**: `yield`, `next()`, `for x in gen()` on cooperative
  `cfrt_fiber_*` fibers
- **Collections**: lists (`cfrt_vec_*` + slicing + negative indices +
  comprehensions), dicts & sets (`cfrt_dict_*` + `in`/`not in`), tuple unpacking
  & swaps (`a, b = b, a`)
- **Strings**: `+`, `*`, `==`/`!=`, `in`, slicing, `len()`, `.upper()`,
  `.lower()`, `.strip()`, `.startswith()`, `.endswith()`, `.find()`,
  `.replace()`, f-strings, `str()`, `chr()`, `ord()`
- **Exceptions**: `try` / `except [Type [as e]]` / `else` / `finally` / `raise`
  with cross-call unwinding
- **Built-ins**: `print`, `len`, `abs`, `min`, `max`, `sum`, `int`, `float`,
  `bool`, `str`, `chr`, `ord`, `isinstance`, `next`, `open` (`.read`/`.write`/`.close`)
- **Built-in Stdlib Modules**:
  - `math` (hardware FP IR + `libm`)
  - `sys` (`platform`, `version`, `maxsize`, `exit`)
  - `time` (`time`)
  - `random` (`seed`, `randint`, `random` on `cfrt_rng_*`)
  - `os` (`getenv`, `remove`, `rename`)
  - `string` (`digits`, `hexdigits`, `ascii_lowercase`, `ascii_uppercase`, `ascii_letters`)
  - `hashlib` (`sha256_hex` / `sha256` on `cfrt_sha256_hex`)
  - `binascii` (`hexlify` on `cfrt_hex_encode`)
  - `re` (`match`, `search` on `cfrt_re_*`)
  - `json` (`dumps`, `get_str`, `get_i64` on `cfrt_json_*`)
- **Additional syntax**: `with <expr> [as <var>]:` context managers (`open()` auto-close + `__enter__`/`__exit__`), keyword arguments at call sites
- **Execution Modes**: in-process JIT (`./cfabric file.py`) **and** standalone
  native executables (`./cfabric -o app file.py`, linking CORE groups automatically)

## `cfpkg` Workflow

```sh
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

Checked-in example workspace: [`examples/cfpkg-python-demo`](../examples/cfpkg-python-demo).
Standalone examples (`raytracer.py`, `rule110.py`, `sudoku.py`, `sudoku_dlx.py`, `quicksort.py`, `world3.py`, `math_mandelbrot.py`, `closures_oop.py`, `generators.py`, `collections_comp.py`, `exceptions_io.py`, `hello.py`): [`examples/python/`](../examples/python/).

## Performance Matrix vs CPython & Numba

Benchmark suite: [`bench/python/run.py`](../bench/python/run.py) (results in [`bench/python/results.txt`](../bench/python/results.txt)).
Measured on Apple Silicon against `/opt/homebrew/bin/python3` (`numba 0.68.1`):

- **CFabric `-o` vs CPython 3**: **11.2× faster geometric mean** (up to **20.6×** on `sqrt_sum`, **19.9×** on `pi_leibniz`, **12.3×** on `harmonic`)
- **CFabric compile (`-o`)**: **50.7 ms geometric mean** (**2.6× faster** than Numba `@njit` cold compile+1st call at 133.8 ms)
- **Standalone binary size**: **33 KB**
- **`gcd_sum`**: CFabric `-o` (`21.83 ms`) **beats Numba warm (`23.12 ms`, 1.06×)**

## Verification

```sh
make CC=clang -j8
make CC=clang build/cfpkg_selftest && ./build/cfpkg_selftest
python3 tests/frontends/python/test_python.py
python3 tests/frontends/micro/test_micro_samples.py
```
