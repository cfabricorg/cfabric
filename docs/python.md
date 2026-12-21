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
- **Additional syntax & dynamic CORE**: `with <expr> [as <var>]:` context managers (`open()` auto-close + `__enter__`/`__exit__`), keyword arguments at call sites, parenthesized tuple literals + `for a, b in iter:` unpacking, module-level globals, `CfDynBox` tagged values, dict methods (`.pop/.setdefault/.update/.keys/.values`), multiple inheritance with C3 MRO (`class D(B, C):`), `getattr`/`setattr`/`hasattr`/`delattr`/`issubclass`, `cls.__name__`, `obj.__class__`, `__init_subclass__`, `async def` / `await` / `asyncio.run` on `CF_RT_GROUP_ASYNC` (`cfrt_fiber_*`).
- **Built-in native HTTP/1.1 (`CF_RT_GROUP_HTTP`)**: optional, **enabled by default** (`CF_RT_HTTP ?= 1`; disable with `make CF_RT_HTTP=0`). Exposes `cf_http.{app,route,route_match,query_get,dispatch,serve}` backed by a reusable, zero-`pthread` **`poll()`-multiplexed** POSIX keep-alive router & TCP server (up to 64 concurrent sockets, query-string & POST/PUT body parsing) in `src/runtime/http/http_core.{h,c}`, **shared across both Python and TypeScript** frontends.
- **PyPI `requirements.txt` support**: `cfpkg import-requirements` parses standard `pip` `requirements.txt`, downloads pure-Python `.whl`/`.tar.gz` archives from PyPI, verifies SHA-256 via `tools/cfpkg/sha256.c`, unpacks to `vendor/<pkg>/`, and wires them into `cfabric.toml` (tested end-to-end on unmodified PyPI `roman==4.2` in [`examples/cfpkg-pypi-demo`](../examples/cfpkg-pypi-demo)).
- **Hybrid `pyhost` + Auto-JIT (`--py-hybrid`)**: `dlopen()`s `libpython` via Stable ABI (`abi3`, zero compile-time `<Python.h>` dependency) to run unmodified PyPI `fastapi`/`pydantic`/`uvicorn` while automatically JIT-compiling eligible functions straight to native ARM64 via a zero-`ctypes` **`METH_FASTCALL` C trampoline** (runtime `ob_type` self-check, automatic `ctypes` fallback, arity `0..6` `int`/`float`/mixed signatures, loop + self-recursion cost gate, zero-fallback `global_ref`/`posonlyargs`/`container_ret` checks, `--py-jit-threshold`, `--py-jit-all`, `--py-jit-stats`).
- **Execution Modes**: in-process JIT (`./cfabric file.py`), standalone native executables (`./cfabric -o app file.py`, linking only referenced CORE groups via `cf_rt_core_symbols_groups_text()`), **and** hybrid `--py-hybrid` mode.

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

# Fetch & SHA-256-verify pure-Python deps from requirements.txt into vendor/
cfpkg import-requirements
```

Checked-in example workspaces:
- [`examples/cfpkg-python-demo`](../examples/cfpkg-python-demo) — multi-package path dependency demo
- [`examples/cfpkg-pypi-demo`](../examples/cfpkg-pypi-demo) — real PyPI `roman==4.2` fetched via `requirements.txt` and compiled natively
- [`examples/cfpkg-fastapi-hybrid`](../examples/cfpkg-fastapi-hybrid) — real PyPI `fastapi` + `pydantic` + `uvicorn` with CFabric auto-JIT ARM64 compute
- [`examples/python/native_http_server.py`](../examples/python/native_http_server.py) — `35 KB` standalone native ARM64 HTTP/1.1 JSON server (zero `libpython`)
Standalone examples (`raytracer.py`, `rule110.py`, `sudoku.py`, `sudoku_dlx.py`, `quicksort.py`, `world3.py`, `math_mandelbrot.py`, `closures_oop.py`, `generators.py`, `collections_comp.py`, `exceptions_io.py`, `hello.py`): [`examples/python/`](../examples/python/).

## 3-Way HTTP Load Matrix (CPython+FastAPI vs Hybrid+FastAPI vs Native HTTP)

Benchmark suite: [`bench/python/fastapi_load.py`](../bench/python/fastapi_load.py) (results in [`bench/python/fastapi_results.txt`](../bench/python/fastapi_results.txt)).
Measured on Apple Silicon (ARM64) with real PyPI `fastapi 0.168.3` + `pydantic 2.14.4` + `uvicorn 0.58.0` vs standalone `35 KB` `CF_RT_GROUP_HTTP` binary (zero `libpython`):

| Endpoint | CPython+FastAPI RPS | Hybrid+FastAPI RPS | **35 KB Native HTTP RPS** | **Native vs CPython** | **Native p50** | CPython p50 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `/health` | 1,986 | 2,002 | **`8,321`** | **`4.2×`** | **`0.110ms`** | 0.48ms |
| `/compute/prime/999983` | 2,031 | 1,914 | **`8,213`** | **`4.0×`** | **`0.147ms`** | 0.47ms |
| `/compute/collatz/837799` | 1,660 | 1,853 | **`7,571`** | **`4.6×`** | **`0.149ms`** | 0.60ms |
| `/compute/collatz_max/2000` | 83 | 1,126 | **`2,193`** | **`26.4×`** | **`0.427ms`** | 11.90ms |
| `/compute/prime_count/10000` | 164 | 1,154 | **`2,306`** | **`14.0×`** | **`0.425ms`** | 6.40ms |

- At concurrency `C=8` on `Hybrid+FastAPI`, `/compute/collatz_max/2000` reached **`2,584 RPS` vs `90 RPS`** (**`28.65×`** higher throughput, **`4.93 ms` vs `103.95 ms`** p99 latency).
- **Multiplexed `poll()` concurrency (`C=1 / C=8 / C=32`, single-threaded, zero `pthread`):**
  - `/health`: **`9,524 RPS`** (`C=1`), **`11,571 RPS`** (`C=8`), **`10,767 RPS`** (`C=32`)
  - `/compute/collatz_max/2000`: **`4,043 RPS`** (`C=1`), **`5,343 RPS`** (`C=8` — **59.4×** vs CPython `C=8` `90 RPS`), **`4,999 RPS`** (`C=32`)
- On `--py-jit-all` across all `1,385` functions in `app.py` + `fastapi` + `starlette` + `pydantic` + `httpx` + stdlib: **`eligible=4 compiled=4 fallback=0 compile_total=0.361ms`** (**100%** of `app.py` compute functions compiled to ARM64; zero wasted fallbacks).
- **Zero-`ctypes` `METH_FASTCALL` micro-benchmarks** (CPython 3.15, ARM64):
  - `lerp(1.5, 5.5, 0.25)` × 200k: **`10.745 ms` (`53.7 ns/call`)** vs `11.654 ms` CPython (**1.08× faster**, **19.1×** vs old `ctypes`)
  - `dist2(3.0, 4.0)` × 200k: **`11.456 ms` (`57.3 ns/call`)** vs `16.405 ms` CPython (**1.43× faster**, **14.8×** vs old `ctypes`)
  - `harmonic(200_000)` × 20 (`float64` ABI): **`4.675 ms`** vs `153.640 ms` CPython (**32.9× faster**)
  - FastAPI `collatz_len(1..20000)`: **`4.60 ms`** (**3.68×** vs old `ctypes` `16.95 ms`)

## Performance Matrix vs CPython & Numba

Benchmark suite: [`bench/python/run.py`](../bench/python/run.py) (results in [`bench/python/results.txt`](../bench/python/results.txt)).
Measured on Apple Silicon (ARM64) against `/opt/homebrew/bin/python3` (`numba 0.68.1`) using in-process `./cfabric --stats` timings (`exec=` and `compile=`):

- **CFabric `exec=` vs CPython 3**: **51.4× faster geometric mean**
- **CFabric JIT compile (`--stats`)**: **0.212 ms geometric mean** (**775× faster** than Numba `@njit` cold compile+1st call at `164.66 ms`; up to **1,238×** on `collatz`)
- **CFabric `exec=` vs Numba warm** (non-trivial loops):
  - **`gcd_sum`**: `17.64 ms` vs `25.71 ms` (**1.46× faster**)
  - **`collatz`**: `6.10 ms` vs `7.26 ms` (**1.19× faster**)
  - **`sqrt_sum`**: `5.02 ms` vs `5.70 ms` (**1.13× faster**)
  - **`harmonic`**: `5.03 ms` vs `5.64 ms` (**1.12× faster**)
  - **`pi_leibniz`**: `5.18 ms` vs `5.56 ms` (**1.07× faster**)
  - **`sieve_count`**: `0.710 ms` vs `0.663 ms` (**0.93×**)
  - **`mandelbrot`**: `1.85 ms` vs `1.70 ms` (**0.92×**)
  - **`sin_sum`**: `7.55 ms` vs `6.27 ms` (**0.83×**)
  - *(Note: `sum_sq` is folded to O(1) `0.001 ms` by Numba/LLVM.)*
- **Standalone binary size**: **33 KB**

### ARM64 & Direct-IR Optimizations Applied
1. **Strength reduction** in `src/frontend/python/py_lower.c`: exact two's-complement `x % 2^k` → `OP_AND(x, 2^k-1)`, `x // 2^k` → `OP_ASR(x, k)`, `x * 2^k` → `OP_SHL(x, k)`, plus float `2.0 * x` → `OP_FADD(x, x)` and `x / 2.0` → `OP_FMUL(x, 0.5)`.
2. **Zero-cost exceptions**: skips `__cf_py_exc_*` globals and `emit_check_exc()` when no `raise`/`try` exists in the program.
3. **On-demand CORE runtime groups**: `py_scan_core_groups()` skips unused CORE runtime groups in JIT (dropping numeric compile time from `5.8 ms` → `~0.19 ms`), and `-o` / hosted object builds across Python, TypeScript, and Wren-native share `cf_rt_core_symbols_groups_text()` for exact transitive symbol-level pruning.
4. **Direct short-circuit branching**: `emit_cond_branch()` eliminates temporary flop slots and redundant `cmp; cset; cmp; b` sequences on `and`/`or`/`not` inside `if`/`while`.

## Verification

```sh
make CC=clang -j8
make CC=clang build/cfpkg_selftest && ./build/cfpkg_selftest
python3 tests/frontends/python/test_python.py
python3 tests/frontends/python/test_dynamic_core.py
python3 tests/frontends/micro/test_micro_samples.py
make CC=clang CF_RT_HTTP=0 cfabric   # optional HTTP disable build check
```
