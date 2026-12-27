# Python Frontend (Direct IR) & `cfpkg` Integration

CFabric includes a dedicated direct-IR Python frontend (`src/frontend/python/`)
that compiles Python AST directly into CFabric's flat 16-byte netlist IR with
**zero C transpilation**.

> Both `--lang=micropython` and `.py --verilog` now also route through the
> direct-IR Python frontend (`src/frontend/python/`, zero C transpilation).
> The legacy MicroPython HLS translator (`src/micro/micro_python.c`) is kept
> only as a fallback when built with `CF_FRONTEND_PYTHON=0`.

## Reusable CORE Runtime Groups

Every generic runtime primitive added for Python lives in a reusable,
language-agnostic CORE capability group so future frontends (Lua, Ruby, JS,
PHP, Wren, V, Rust) can reuse it directly:

| Group | Source | Capabilities |
| :--- | :--- | :--- |
| `CF_RT_GROUP_BIGINT` | `src/runtime/bigint/bigint_core.c` | `cfrt_bigint_*` (integer promotion, arithmetic and conversions) |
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

## Integer promotion

Standalone native Python programs and the CLI JIT keep ordinary integers in
one signed 64-bit slot. Addition, subtraction and multiplication check for
overflow inline. The lowest 2³² signed values are reserved for handles, so
integers in that interval also use the runtime. Results return to inline
storage when they fit. For example, `(2 ** 100 + 7) - 2 ** 100` produces
the inline integer `7`.

The [shared arithmetic](../src/runtime/bigint/bigint.h) operates on a sign
and 32-bit words. Its callers supply storage and lifetime management.
TypeScript uses its existing boxes and constant folder. Python adjusts
truncating division for floor division and divisor-signed remainders.
For example, `-7 // 3` is `-3` and `-7 % 3` is `2`.

At loop boundaries the runtime periodically reclaims temporary numbers and
reuses their slots. It traces locals, globals, lists, dictionaries, objects
and closures, and preserves values created before the loop for callers.
Programs using generators or async fibers defer collection to shutdown
because suspended frames may hold references. Native exports, CPython extension
and hybrid scalar entry points, Verilog, WebAssembly and RV32 retain fixed-width
integers. The tagged bigint runtime needs a native link and 64-bit handles.
Integer powers use the exponent's runtime sign. A negative exponent yields
a float, while a nonnegative exponent keeps the result exact. Equal promoted
integers share a handle for dictionary lookups. External library arguments
still require the declared machine type.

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
- **PyPI `requirements.txt` support**: `cfpkg import requirements` parses standard `pip` `requirements.txt`, downloads pure-Python `.whl`/`.tar.gz` archives from PyPI, verifies SHA-256 via `tools/cfpkg/sha256.c`, unpacks to `vendor/<pkg>/`, and wires them into the package manifest (tested end-to-end on unmodified PyPI `roman==4.2` in [`examples/cfpkg-pypi-demo`](../examples/cfpkg-pypi-demo)).
- **Hybrid `pyhost` + Auto-JIT (`--py-hybrid`)**: `dlopen()`s `libpython` via Stable ABI (`abi3`, zero compile-time `<Python.h>` dependency) to run unmodified PyPI `fastapi`/`pydantic`/`uvicorn`/`django` while automatically JIT-compiling eligible functions straight to native ARM64 via a zero-`ctypes` **`METH_FASTCALL` C trampoline** (runtime `ob_type` self-check, automatic `ctypes`/CPython fallback, arity `0..6` `int`/`float`/mixed signatures, loop + self-recursion + pure call-graph cost gate, `if <cond>: raise ...` guard fallback, `__code__` pre-filter, `PyUnicode_*` ABI readiness).
- **Execution Modes** (4 modes):
  1. In-process JIT (`./cfabric file.py`)
  2. Standalone native executables (`./cfabric -o app file.py`, `33 KB` zero-dependency binary linking only referenced CORE groups via `cf_rt_core_symbols_groups_text()`)
  3. Hybrid `--py-hybrid` mode (embedded CPython + PEP 669 `sys.monitoring` runtime hot-JIT)
  4. Ahead-of-time C-extension builder (`./cfabric --build-py-ext -o mod.so mod.py`, or any native frontend, `~49 KB` `.so` imported directly by stock CPython with zero runtime JIT/W^X; see [Multi-Language Extensions](#multi-language-extensions---build-py-ext))

## Production Controls, Runtime Hot-JIT & Security Hardening

### Production Flags & Environment Controls
| Flag / Env | Purpose |
| :--- | :--- |
| `CFABRIC_PY_JIT=0` | Instant kill-switch — disables JIT initialization and runs purely on CPython without redeploying |
| `--py-jit-allowlist=mod1,mod2` | Opt-in module allowlist (prefix-matched; security denylist always takes precedence) |
| `--py-jit-all` | Scan imported third-party modules (skips denylisted modules and `LazySettings`/`LazyObject` proxies) |
| `--py-jit-threshold=N` | PEP 669 `sys.monitoring` hot-function call threshold (default `10`; `0` disables monitoring hook) |
| `--py-jit-stats` | Plain-text JIT summary on `stderr` (`eligible`, `compiled`, `hot_promoted`, `overflow_fallbacks`, `compile_total`) |
| `--py-jit-stats-json` | Single-line structured JSON stats on `stderr` for Prometheus / log ingestion |
| `--py-build-ext` / `--build-py-ext` | Emit a standalone Stable-ABI `.so` C-extension (`METH_FASTCALL`, no `<Python.h>` required) from the selected frontend |
| `--py-export=a,b` | With `--build-py-ext`, export only the named functions (overrides the default visibility rules) |

### Runtime Hot-Function Auto-JIT (PEP 669 `sys.monitoring`)
- When `--py-hybrid` runs with `--py-jit-threshold > 0`, CFabric claims the first free `sys.monitoring` tool ID (`1..5`) and registers a lightweight `PY_START` callback.
- Functions crossing the threshold (including lazily imported modules via `importlib`) are checked against the allowlist/denylist, compiled to `METH_FASTCALL`, patched into `mod.__dict__`, and immediately silenced via `sys.monitoring.DISABLE` for **zero steady-state overhead**.
- `code.co_filename` is matched before inspecting `sys.modules`, and all probes are guarded with `isinstance(mod, types.ModuleType)` and `type(v) is types.FunctionType` so lazy proxies (such as Django's `LazySettings`) are never triggered.

### Security & Safety Guarantees
- **Strict `METH_FASTCALL` boundary**: Checks argument count, exact `PyLong`/`PyFloat`/`PyUnicode` types, and `PyErr_Occurred()` after `PyLong_AsLongLong` — values outside signed `int64` (`1 << 80`, `-(1 << 80)`) clear the error, increment `overflow_fallbacks`, and fall back cleanly to CPython.
- **Raise-guard fallback**: Top-level `if <cond>: raise ...` guards on integer/mixed functions fall back to CPython so the exact original exception is raised; float-return functions skip sentinel rewriting to prevent returning raw sentinels.
- **Security-sensitive module denylist**: `hashlib`, `hmac`, `secrets`, `ssl`, `cryptography`, and `decimal` are always excluded even under `--py-jit-all` or `--py-jit-allowlist`.
- **W^X JIT memory**: Apple Silicon macOS uses `MAP_JIT` + per-thread `pthread_jit_write_protect_np` toggle; non-`MAP_JIT` targets use `PROT_READ | PROT_WRITE` → `mprotect(PROT_READ | PROT_EXEC)`.
- **Native `CF_RT_GROUP_HTTP` hardening**: Requires `\r\n\r\n` terminator, validates control-char-free `method` and `/`-prefixed `path`, caps headers at `64`, rejects duplicate `Content-Length` and `Content-Length` + `Transfer-Encoding` smuggling probes (`400 Bad Request` + `Connection: close`), rejects oversized declared `Content-Length` (`413 Payload Too Large` + `Connection: close`), and uses a finite `30000 ms` `poll()` timeout.

> **Production scope note**: Web frameworks remain largely dynamic Python — across 821 official Django `stable/6.0.x` tests (`urlpatterns`, `httpwrappers`, `utils_tests`), CFabric achieves **100% CPython 3.15 parity** (`fallback=0`, `1442ms` vs `1527ms` wall), while Django's own framework internals remain `0 / 2,013 (0.00%)` eligible. In production apps, the real wins come from compiling your **hot compute modules** via `--py-build-ext` or `--py-hybrid --py-jit-allowlist=...` and serving edge JSON routes with `CF_RT_GROUP_HTTP` behind a TLS reverse proxy.

## `cfpkg` Workflow

```sh
cfpkg new --lang python --lib py_math
cfpkg new --lang python app
cd app
cfpkg add py_math --path ../py_math
cfpkg run
cfpkg tree
cfpkg test -p py_math

# Convert a PEP 621 pyproject.toml to cfpkg.toml
cfpkg import pyproject --dry-run pyproject.toml

# Fetch & SHA-256-verify pure-Python deps from requirements.txt into vendor/
cfpkg import requirements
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

| Benchmark | `.py` | `.pyc` | CF size | CF compile | CF `exec=` | CF `-o` wall | CPython | Numba cold | Numba warm | `exec=` vs Numba | Compile vs Numba |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `collatz` | 358 B | 821 B | 33 KB | 0.234ms | 5.85ms | 10.69ms | 420.35ms | 361.82ms | 6.05ms | 1.03x | 1548x |
| `fib_rec` | 155 B | 631 B | 33 KB | 0.176ms | 9.65ms | 14.82ms | 303.58ms | n/a | n/a | n/a | n/a |
| `gcd_sum` | 267 B | 749 B | 33 KB | 0.258ms | 19.23ms | 27.69ms | 286.21ms | 191.17ms | 28.47ms | 1.48x | 742x |
| `harmonic` | 162 B | 565 B | 33 KB | 0.179ms | 5.45ms | 11.08ms | 202.03ms | 152.39ms | 5.86ms | 1.08x | 850x |
| `mandelbrot` | 546 B | 1097 B | 33 KB | 0.249ms | 2.02ms | 6.00ms | 90.70ms | 153.99ms | 1.78ms | 0.88x | 619x |
| `pi_leibniz` | 216 B | 664 B | 33 KB | 0.359ms | 8.30ms | 15.11ms | 420.83ms | 193.08ms | 6.37ms | 0.77x | 538x |
| `sieve_count` | 367 B | 847 B | 33 KB | 0.424ms | 2.30ms | 9.05ms | 54.97ms | 208.69ms | 0.768ms | 0.33x | 492x |
| `sin_sum` | 212 B | 732 B | 33 KB | 0.237ms | 8.07ms | 13.01ms | 141.40ms | 185.32ms | 10.39ms | 1.29x | 783x |
| `sqrt_sum` | 168 B | 591 B | 33 KB | 0.233ms | 6.18ms | 13.55ms | 419.28ms | 174.95ms | 6.44ms | 1.04x | 752x |
| `sum_sq` | 135 B | 490 B | 33 KB | 0.198ms | 0.197ms | 6.16ms | 68.12ms | 165.28ms | 0.001ms | 0.00x | 833x |

- **CFabric `exec=` vs CPython 3**: **44.1× faster geometric mean**
- **CFabric JIT compile (`--stats`)**: **0.245 ms geometric mean** (**782× faster** than Numba `@njit` cold compile+1st call at `191.75 ms`; up to **1,548×** on `collatz`)
- *(Note: `sum_sq` is folded to O(1) `0.001 ms` by Numba/LLVM.)*

### Artifact & Deployment Footprint
- **Geometric mean `.py` source**: **`234 B`**
- **Geometric mean `.pyc` bytecode**: **`701 B`** (requires CPython runtime)
- **Geometric mean CFabric standalone binary**: **`33 KB`** (**zero runtime dependency**)
- **CPython runtime footprint**: **`65.6 MB`** (`exe 34 KB + stdlib 65.6 MB`; framework `Python` binary not included in `LIBDIR`/`LDLIBRARY` on Homebrew macOS)
- **Numba + `llvmlite` footprint**: **`151.9 MB`** (`numba 26.7 MB + llvmlite 125.2 MB`, on top of CPython)

### AOT C-Extension Matrix (`--py-build-ext` in Stock CPython 3.15)
All 10 benchmarks from [`bench/python/`](../bench/python/) compiled with `./cfabric --py-build-ext -o <name>.so` and imported directly into stock Python 3.15 (`types.BuiltinFunctionType`, zero `cfabric` runtime, zero JIT/W^X):

| Module | Build | `.so` | CPython | CF `.so` | Speedup | Parity |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| `collatz` | 126ms | 49.5KB | 376.38ms | 7.35ms | **51.2×** | PASS |
| `fib_rec` | 88ms | 49.4KB | 260.27ms | 12.20ms | **21.3×** | PASS |
| `gcd_sum` | 95ms | 49.4KB | 254.62ms | 22.89ms | **11.1×** | PASS |
| `harmonic` | 87ms | 49.2KB | 174.65ms | 6.96ms | **25.1×** | PASS |
| `mandelbrot` | 91ms | 49.2KB | 65.67ms | 2.32ms | **28.3×** | PASS |
| `pi_leibniz` | 79ms | 49.2KB | 354.79ms | 6.92ms | **51.2×** | PASS |
| `sieve_count` | 80ms | 49.5KB | 24.35ms | 0.81ms | **30.0×** | PASS |
| `sin_sum` | 77ms | 49.3KB | 116.09ms | 11.42ms | **10.2×** | PASS |
| `sqrt_sum` | 92ms | 49.2KB | 320.73ms | 6.90ms | **46.5×** | PASS |
| `sum_sq` | 97ms | 49.2KB | 47.80ms | 0.21ms | **223.2×** | PASS |

### Multi-Language Extensions (`--build-py-ext`)

`--py-build-ext` (alias `--build-py-ext`) is not limited to Python sources. Any
frontend that lowers a function to a scalar C-ABI core can be compiled into the
same standalone Stable-ABI CPython extension:

```sh
./cfabric --build-py-ext -o ckern.so ckern.c
./cfabric --build-py-ext -o rkern.so rkern.rs
python3 -c 'import ckern; print(ckern.add(20, 22))'
```

The builder compiles the input to a relocatable object, generates a small
`METH_FASTCALL` shim with `cc -O2 -shared`, and links it into the `.so` (no
`libpython`, no `<Python.h>`, no runtime JIT). The output basename is the
module name (`-o kernels.so` → `import kernels`).

| Frontend | Exported by default | Notes |
| :--- | :--- | :--- |
| Python | top-level functions | existing `--py-build-ext` behaviour |
| C | non-`static` functions | plain C names |
| Vala | non-`private` top-level functions | scalar parameters/returns only |
| TypeScript | top-level `export function` declarations | `export default function` is exported as `default` |
| Typed Forth | all user-defined words | use `--py-export` to pick a subset |
| Rust | `pub fn` | non-generic functions only |
| V | functions marked `@[export: 'name']` | plain `pub fn` stays internal; export attribute is V's C-ABI convention |
| Fab | all top-level functions | scalar signatures only |
| HolyC | `public` functions | non-public functions are internal |

Export conventions:
- Explicit selection: `--py-export=add,scale` limits the module to those cores
  (matched against the core name or the Python-visible name), even if they
  would otherwise be hidden. With no match the build fails with
  "no exportable pure scalar functions".
- Exportable signatures are scalar only: `i8`–`u64`, `f32`/`f64`, `bool`, and
  `void` returns, up to 6 parameters. Pointer, slice, struct, string, generic
  and variadic functions are skipped. Python `int` arguments are checked
  strictly (`PyLong_Type`); floats accept `int` or `float`; wrong arity/type
  raises `TypeError`, out-of-range or negative-to-unsigned raises
  `OverflowError`, and `void` returns `None`.
- Wrapper names that would not be valid Python identifiers (or that collide
  with an earlier core) are skipped.
- The `.so` is AOT: there is no fallback interpreter inside it. Use
  `--py-hybrid` when a module needs dynamic Python features at runtime.
- Tests: `make test-py-ext` (`tests/frontends/python/test_py_ext_multilang.py`).

### WebAssembly (`--target=wasm`, `--wasm-js`, `--target=wasm32-wasi`)
CFabric compiles Python, C, and scalar TypeScript directly to compact, `wasm-validate`-clean WebAssembly modules suitable for **Cloudflare Workers, browsers, Node, Bun, and WASI**:
- **Clean exports**: internal `__cf_py_` prefixes are stripped (e.g. `exports.run()`, `exports.collatz_len()`).
- **ES-module glue (`--wasm-js`)**: emits `<out>.mjs` exporting `instantiate(wasmSource, extraEnv = {})` with `Math.*`, `fmod`, and a lightweight `printf` reader over linear `memory`.
- **Minimal WASI (`--target=wasm32-wasi` / `--wasm-wasi`)**: imports `wasi_snapshot_preview1.proc_exit` and exports `_start()`.

```sh
cfabric --target=wasm --wasm-js -o collatz.wasm bench/python/collatz.py
```

```js
// Cloudflare Worker / Node / Bun / Browser
import wasm from "./collatz.wasm";
import { instantiate } from "./collatz.mjs";
const { exports } = await instantiate(wasm);
console.log(exports.run()); // 323 (560-byte .wasm)
```

| Benchmark | `.wasm` size | `wasm-validate` | Node/V8 |
| :--- | ---: | :--- | ---: |
| `collatz` | **`560 B`** | `VALID` | `16.23 ms` |
| `fib_rec` | **`336 B`** | `VALID` | `11.02 ms` |
| `gcd_sum` | **`472 B`** | `VALID` | `26.82 ms` |
| `harmonic` | **`512 B`** | `VALID` | `21.08 ms` |
| `mandelbrot` | **`743 B`** | `VALID` | `4.45 ms` |
| `pi_leibniz` | **`640 B`** | `VALID` | `20.67 ms` |
| `sieve_count` | **`699 B`** | `VALID` | `1.58 ms` |
| `sin_sum` | **`609 B`** | `VALID` | `54.26 ms` |
| `sqrt_sum` | **`446 B`** | `VALID` | `21.45 ms` |
| `sum_sq` | **`393 B`** | `VALID` | `1.24 ms` |

### ARM64 & Direct-IR Optimizations Applied
1. **Strength reduction** in `src/frontend/python/py_lower.c`: exact two's-complement `x % 2^k` → `OP_AND(x, 2^k-1)`, `x // 2^k` → `OP_ASR(x, k)`, `x * 2^k` → `OP_SHL(x, k)`, plus float `2.0 * x` → `OP_FADD(x, x)` and `x / 2.0` → `OP_FMUL(x, 0.5)`.
2. **Zero-cost exceptions**: skips `__cf_py_exc_*` globals and `emit_check_exc()` when no `raise`/`try` exists in the program.
3. **On-demand CORE runtime groups**: `py_scan_core_groups()` skips unused CORE runtime groups in JIT (dropping numeric compile time from `5.8 ms` → `~0.19 ms`), and `-o` / hosted object builds across Python, TypeScript, and Wren-native share `cf_rt_core_symbols_groups_text()` for exact transitive symbol-level pruning.
4. **Direct short-circuit branching**: `emit_cond_branch()` eliminates temporary flop slots and redundant `cmp; cset; cmp; b` sequences on `and`/`or`/`not` inside `if`/`while`.

## Verification

```sh
make CC=clang check
make CC=clang build/cfpkg_selftest && ./build/cfpkg_selftest
python3 tests/frontends/python/test_python.py
python3 tests/frontends/python/test_dynamic_core.py
python3 tests/frontends/python/test_pyhost_fastcall.py
python3 tests/frontends/python/test_http_core.py
python3 tests/frontends/python/test_decorators.py
python3 tests/frontends/python/test_coverage_ext.py
python3 tests/frontends/python/test_security_hardening.py
python3 tests/frontends/python/test_production_features.py
python3 tests/test_wasm_multi.py
python3 tests/frontends/micro/test_micro_samples.py
make CC=clang CF_RT_HTTP=0 cfabric   # optional HTTP disable build check
```


### Explicit scalar native library ABI

For native CFabric multi-TU projects, `@cfabric_extern` declares a symbol
implemented by another translation unit with a `pass` body, and
`@cfabric_export` exports a top-level Python function as its exact native symbol
name. Both require explicit `i32` parameter and result annotations, at most
four positional parameters, no defaults, no asynchronous or generator exports.
These are CFabric-specific declarations, not CPython decorators. Export units
contain only function definitions (no implicit module initialization), and are
compiled to a native object with `cfabric -c`. Ordinary Python programs retain
their normal entry point. The ABI is signed `int32_t`, matching TypeScript's
`Int32` and C's `int32_t`; integer arguments must fit that range.
See [the cfpkg polyglot example](../examples/cfpkg_polyglot_demo/README.md).
