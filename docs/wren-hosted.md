# Hosted Wren baseline (`--lang=wrenvm`)

CFabric now exposes two Wren profiles:

| Profile | Selection | Execution model | Status |
| :--- | :--- | :--- | :--- |
| **MicroWren** | `.wren` / `--lang=wren` | Static, closed-world Wren subset translated to C99; native and scalar HLS | Experimental; see [micro-wren.md](micro-wren.md) |
| **Hosted Wren** | `--lang=wrenvm` | Full Wren on the pinned upstream bytecode VM, running natively on the host | Baseline / oracle / future fallback |

Hosted Wren is the first tier of the Wren plan: get the complete language,
garbage collector, fibers, modules and error behaviour right before replacing
hot paths with native code. It **runs scripts directly**; it does not yet emit a
CFabric object, executable, wasm module or Verilog.

## Usage

```sh
make
./cfabric --lang=wrenvm script.wren
```

The `.wren` extension stays bound to MicroWren so existing native/HLS programs
do not change meaning. Select the hosted profile explicitly with
`--lang=wrenvm` (aliases: `wren-hosted`, `wrenvm`). Because there is no default
extension for the hosted profile, passing `.wren` without `--lang` still picks
MicroWren.

Supported in the hosted profile:

- The complete Wren language: classes, inheritance, operator methods, closures,
  fibers, lists, maps, ranges, strings, GC and modules.
- `import` resolution relative to the importing module, including bare imports
  beside the importer, plus built-in optional modules `random` and `meta`.
- Upstream-compatible diagnostics and exit statuses: `65` for compile errors,
  `70` for runtime errors, `0` on success.
- Program arguments after the script are currently not exposed to Wren.

Compile-output modes are rejected explicitly:

```text
cfabric: --lang=wrenvm is the hosted baseline runner and runs directly;
native/object/Verilog output is not implemented yet
(use --lang=wren for the static MicroWren profile)
```

## Embedded runtime

`third_party/wren/` vendors the upstream Wren VM plus optional modules at
revision `99d2f0b8fc2686134b32b18166e037639f7e9f2c`. The VM still reports API
version 0.4.0, but this revision includes the GC root fixes that older tag
0.4.0 lacks. It is MIT-licensed; see `third_party/wren/LICENSE` and
`third_party/wren/README.cfabric.md`.

Integration code lives in `src/frontend/wrenvm/wrenvm.c`:

- Writes `System.print`/`System.write` output to stdout.
- Reports compile errors, runtime errors and stack frames with the same
  `[module line N] ...` shape as upstream's test runner.
- Resolves relative and importer-local modules to `.wren` files.
- Implements the optional modules through the VM's built-in implementations.

One small upstream patch adds `cfWrenSetGcStress(int)` to `wren_vm.c`. It is the
runtime-selectable equivalent of upstream's compile-time
`WREN_DEBUG_GC_STRESS`: when enabled, the GC collects before every allocation.
This is what powers the stress environment variable below.

The VM is compiled into the normal `cfabric`/`libcfabric` build when legacy
micro frontends are enabled (the default). `make FRONTENDS=vala` does not build
the hosted Wren profile.

## GC stress testing

```sh
CF_WREN_GC_STRESS=1 ./cfabric --lang=wrenvm script.wren
```

This forces a collection before every allocation. It is intentionally much
slower than normal execution and is used to catch missing roots. The hosted
smoke tests in `tests/frontends/wren/test_wrenvm.py` run their core programs
under both normal and stress modes.

## Upstream conformance oracle

Wren's own runner expects a binary at `bin/wren_test` inside a checkout. The
harness creates an isolated temp overlay with a wrapper that invokes
`cfabric --lang=wrenvm`, leaving the checkout untouched.

```sh
# Use an existing Wren checkout (current revision, or the pinned one):
WREN_REPO=/path/to/wren \
  python3 tests/frontends/wren/run_upstream_suite.py --suite language

# Or fetch the pinned revision into a temporary checkout:
python3 tests/frontends/wren/run_upstream_suite.py --fetch --suite language

# Diagnostic GC-stress run:
python3 tests/frontends/wren/run_upstream_suite.py --fetch --gc-stress
```

Current result at the pinned revision:

- **Normal hosted baseline:** `All 365 tests passed (997 expectations).`
  (upstream `test.py` language/core suite; API and benchmark suites are separate
  and exercise host C APIs not part of this runner).
- **Collect-on-every-allocation stress:** not green. It exposes upstream VM root
  bugs in class-attribute tests and five-second timeouts in allocation-heavy
  tests. Treat this mode as a diagnostic and root-liveness tool, not a release
  gate until those VM bugs are fixed. Normal allocation-threshold GC is covered
  by the suite above.

## Tests

```sh
make test-wrenvm
python3 tests/frontends/wren/test_wrenvm.py
```

The local suite covers core syntax, closures/upvalues, inheritance and
operators, fibers, optional modules, relative and bare imports, GC stress,
compile/runtime error codes, rejected output modes, and verifies that `.wren`
still selects MicroWren.

## Native profile

`--lang=wren-native` is the dynamic native profile; see
[the native guide](wren-native.md). It compiles closed-world Wren classes and
methods to native code with boxed values, heap objects, shared identity, a
precise shared CORE mark-sweep GC, shadow-rooted frames, stackful fibers and
monomorphic/two-way inline caches. Numeric fast paths guard argument tags and
deopt to compact bytecode prototypes, including mid-frame snapshots for
closures, fields and loops; an optional embedded Wren source compiler and
bytecode VM implements the `meta` module over the same heap/class model. The
native profile is tested differentially against this hosted VM and passes the
pinned upstream `language` (365), `core` (418), `limit` (17), `meta` (6),
`random` (19) and `regression` (21) suites, with differential cases repeated
under GC stress and forced-deopt runs. Supported hosted targets also link the
selected shared CORE groups and runtime in-process for `-o`/`--exe`, with
`--linker=system` keeping the external toolchain fallback.
