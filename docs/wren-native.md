# Native Wren vertical slice (`--lang=wren-native`)

CFabric now has three Wren profiles:

| Profile | Selection | Semantics | Output |
| :--- | :--- | :--- | :--- |
| **MicroWren** | `.wren` / `--lang=wren` | Static closed-world subset, value-semantics structs | Native, JIT and scalar Verilog/HLS |
| **Hosted Wren** | `--lang=wrenvm` | Complete Wren on the pinned upstream VM | Direct host run (semantic oracle/fallback) |
| **Native Wren** | `--lang=wren-native` | Closed-world dynamic Wren slice with boxed values and heap objects | Native direct JIT, `-o` executable, `-c` object |

The native profile is the first native-code tier for real Wren semantics: numbers
are doubles, instances have reference identity, `toString` is honoured by
`System.print`, and dispatch is dynamic across class values. It lowers to C99
that is compiled through CFabric's ordinary C pipeline, so it works with the
direct JIT and native executable/object output. It does not invent a second
backend.

```sh
make
./cfabric --lang=wren-native script.wren
./cfabric --lang=wren-native -o script script.wren
```

`--verilog`, `--wasm`, `--jvm` and other non-native output modes are rejected:
the static/HLS profile is MicroWren. The native profile currently targets
hosted native runs/objects.

## Accepted slice

```wren
class Counter {
  construct new(start) {
    _n = start
  }
  add(x) {
    _n = _n + x
  }
  value { _n }
  toString { "counter" }
}

var c = Counter.new(1)
c.add(2)
var d = c
d.add(10)
System.print(c.value)   // 13: shared reference semantics
System.print(d)         // counter (uses toString)
System.print(7 / 2)     // 3.5: all numbers are doubles
```

Supported:

- Classes, scalar instance fields, constructors, getters, instance/static
  methods, overloading by arity, `this`, private `_field` access.
- First-class class values in variables (`var cls = Counter`,
  `cls.new(...)`); constructor/static/instance dispatch is resolved at runtime.
- Module-level `var` variables in top-level code. As in Wren, methods do not
  close over module variables; class names remain visible inside methods.
- `if`/`else`, `while`, inclusive `for (i in a..b)`, exclusive
  `for (i in a...b)`, `break`, `continue`, `return`.
- Arithmetic (`+ - * / %`), comparisons (`== != < <= > >=`), logical
  `! && ||`, ternary `?:`, unary `-`, string concatenation with `+`.
- Booleans, `null`, strings, doubles; `System.print` / `System.write`.
- Custom `toString` getters used by printing objects.
- Assignment and compound assignment (`+= -= *= /= %=`) are accepted as
  convenience extensions; the parser also treats newlines as whitespace, so
  programs do not have to be formatted exactly like upstream Wren requires.

Explicitly outside this slice:

- Lists, maps, ranges as values, closures/`Fn`, fibers, modules/`import`,
  foreign classes/methods, inheritance/`super`, operator methods, setters,
  static fields, string interpolation and bitwise/shift operators.
- A garbage collector: object allocation and field/string storage use `malloc`
  and are reclaimed by process exit, not during execution.
- A shadow-root stack and VM fallback/deoptimization. A dynamic type or lookup
  failure terminates with a `wren-native: runtime error: ...` diagnostic and
  exit code 70.
- Guaranteed left-to-right evaluation of method arguments: argument expressions
  are emitted as C initializer lists today, whose evaluation order C leaves
  unspecified. This needs temporaries before claiming full Wren ordering.
- Verilog/HLS generation. Use MicroWren for synthesizable programs.

## Runtime and dispatch

The generated translation unit is self-contained:

- `WrnVal` is a flat tagged struct with `NUM`, `BOOL`, `STR`, `OBJ`, `CLASS` and
  `NULL` tags. This intentionally avoids NaN-tagging in the first native tier;
  specializing/unboxing is a later optimization.
- `WrnObj` has a class pointer, field count and `WrnVal` field array.
- `WrnClass` has a name, field count and a table of `WrnMethod` descriptors.
- Every compiled method has the uniform signature
  `WrnVal fn(WrnVal self, int argc, WrnVal *argv)`. Constructors allocate a
  fresh object, initialize it, and return it. Static/getter methods use the same
  ABI (`self` is the class value for static calls).
- Method symbols are interned by name and arity (`m:add/1`), with getters using
  distinct symbols (`g:value`). Lookup checks static/constructor entries for
  class receivers and instance entries for object receivers.
- Each call site owns a `WrnIC` slot in a static pool. The first call resolves
  the method and records `(class, symbol, method)`; the fast path compares the
  receiver class and jumps through the cached function pointer. A class change
  at the same site updates the cache. Up to 4096 call sites are accepted.
- The runtime is emitted in the same C translation unit (no external CFabric
  runtime library), so `-c` objects and executables remain self-contained apart
  from libc.

Runtime helpers implement checked arithmetic, equality, string concatenation,
field access, class/object allocation, dispatch, printing and runtime errors.
They are deliberately small and readable so a later version can replace them
with GC-aware allocation and deoptimization stubs.

## Verification

```sh
make test-wren-native
python3 tests/frontends/wren/test_wren_native.py
```

The test runs each differential program through both `--lang=wrenvm` (hosted
upstream VM) and `--lang=wren-native` and requires identical stdout. Coverage
includes:

- reference semantics and `toString`,
- static recursion, overloaded arity and getters,
- changing class values and a polymorphic call site that updates an inline
  cache,
- chained constructor/method/getter calls and field updates,
- control flow, strings, `null`, booleans, ternary and output helpers,
- standalone `-o` executable generation,
- runtime errors returning exit code 70,
- compile diagnostics for unsupported constructs and duplicate signatures,
- rejection of non-native output modes.

Debugging: `CF_WREN_NATIVE_DUMP_C=1 ./cfabric --lang=wren-native file.wren`
prints the generated C to stderr before compilation.

## Next steps

1. Replace `malloc` with a precise mark-and-sweep collector and explicit
   shadow-root stack at safepoints (allocation and calls), with the existing
   hosted suite and collect-per-allocation stress as the correctness gate.
2. Add guards + deoptimization/fallback to `--lang=wrenvm` for dynamic cases
   the compiled slice cannot handle, then widen the accepted slice toward
   lists, closures and modules.
3. Extend inline caches, unbox numeric fast paths, and specialize monomorphic
   methods without changing observable Wren semantics.
