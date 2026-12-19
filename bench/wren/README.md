# Wren benchmark matrix

`bench/benchmark_wren.py` compares original `wren_cli` with CFabric's hosted
Wren VM profile and the native Wren slice. Workloads are ordinary `.wren`
files under this directory, shared by every engine that supports them.

```sh
python3 bench/benchmark_wren.py --check
python3 bench/benchmark_wren.py --runs 7
python3 bench/benchmark_wren.py --runs 7 --json bench/wren/results.json
```

The harness auto-detects `wren_cli`, `wren`, `$WREN`, or `--wren PATH`. On the
current development machine it uses `/opt/homebrew/bin/wren_cli` (`wren 0.4.0`).

## What is timed

All timings are external wall-clock samples around complete subprocesses, with
one warm-up and a median of `--runs` samples.

| Column | Command | Includes |
| :--- | :--- | :--- |
| Wren CLI | `wren_cli file.wren` | process startup + compile + execute |
| wrenvm | `cfabric --lang=wrenvm file.wren` | process startup + VM compile + execute |
| Native JIT | `cfabric --lang=wren-native file.wren` | process startup + native compilation + execute |
| AOT compile | `cfabric --lang=wren-native -o bin file.wren` | native compilation and executable creation |
| AOT run | `bin` | startup + execute of a prebuilt native executable |
| AOT total | compile + AOT run | complete build-and-run cost |

`Run ×` is original Wren time divided by native AOT run time; values above 1
mean the native executable is faster. `AOT total ×` does the same for compile +
run. Original Wren has no AOT/compile-only mode (`wren_cli --help` exposes only
`file`, `--help` and `--version`), so its compile and execute phases cannot be
separated honestly.

Every timed command's stdout is first compared against original Wren's output;
the command fails if any engine differs.

## Workloads

| File | Purpose | Native slice |
| :--- | :--- | :---: |
| `noop.wren` | process/startup baseline | yes |
| `fib.wren` | recursive static method calls | yes |
| `loops.wren` | boxed arithmetic in a `for` range | yes |
| `dispatch.wren` | alternating classes at one call site (IC misses) | yes |
| `alloc.wren` | object and string allocation with GC pressure | yes |
| `interp.wren` | string interpolation and `toString` dispatch | yes |
| `lists.wren` | list growth, indexed assignment and iteration | yes |
| `maps.wren` | map literals, lookups, updates and `containsKey` | yes |
| `inherit.wren` | inherited getters, `super` calls, setters and operators | yes |
| `builtins.wren` | number and string primitive built-ins | yes |
| `closures.wren` | closure calls and upvalue mutation | yes |
| `collections.wren` | lists, maps, closures and collection APIs | yes |
| `fibers.wren` | fiber yield/resume switches | yes |

All workloads stay inside the native slice and are shared by all three
engines.

## Reading results

- A source-run engine pays compilation on every invocation; native AOT run does
  not, so compare `AOT run` against Wren CLI for execution speed and `AOT
  total` for build-and-run speed.
- `noop` shows that process startup itself is a large fraction of short runs.
- Native arithmetic uses inline numeric fast-path macros, known targets call
  directly, and only reference-capable temporaries enter the shadow root stack.
  Methods use a conservative per-frame root base and 8-byte NaN-boxed
  `WrnVal` storage. On ARM64 hosts, steady-state fiber switching enters a
  direct executable fast-switch stub (`cfrt_fiber_switch_fn`) and zero-arg
  `m:call/0` fiber calls bypass `wrn_call_ic()` via `wrn_call_0_ic()`.
  See `docs/wren-native.md` for a full 7-run median matrix (`d0e8529d`:
  1.23×–20.00× `AOT run`, 1.08×–7.35× `AOT total` on non-`noop` workloads).
- `interp` and `builtins` exercise dynamic primitive/`toString` dispatch and
  string allocation; `lists`, `maps`, `inherit` and `closures` exercise
  GC-managed collections, inheritance/`super`, setters, operator methods and
  captured upvalue cells. Native maps
  use insertion-ordered entries backed by an open-addressed hash index, but
  printing order still differs from upstream Wren's hash-table order, so
  `maps.wren` prints lookup results rather than the map itself.
- Timing is machine- and load-dependent. Results are not a CI gate; `--check`
  is the deterministic correctness check.
