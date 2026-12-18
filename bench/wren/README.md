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
| `collections.wren` | lists, maps and closures | no |
| `fibers.wren` | fiber yield/resume switches | no |

The first four are valid upstream Wren and stay inside the native slice. The
last two compare only the two full-Wren VM profiles.

## Reading results

- A source-run engine pays compilation on every invocation; native AOT run does
  not, so compare `AOT run` against Wren CLI for execution speed and `AOT
  total` for build-and-run speed.
- `noop` shows that process startup itself is a large fraction of short runs.
- Native arithmetic uses inline numeric fast-path macros, known targets call
  directly, and only reference-capable temporaries enter the shadow root stack.
  Methods still use a conservative per-frame root base and boxed `WrnVal`
  storage, so the matrix is intended to show where further root-liveness and
  unboxing work pays off.
- Timing is machine- and load-dependent. Results are not a CI gate; `--check`
  is the deterministic correctness check.
