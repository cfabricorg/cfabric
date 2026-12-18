# MicroWren (`.wren`)

MicroWren is CFabric's **closed-world Wren-syntax subset**. It translates Wren
source to C99 through a real lexer, parser and static semantic pass, then takes
the ordinary CFabric pipeline. The same program can therefore be JIT/AOT
compiled on a hosted target or, when it stays inside the scalar subset, emitted
as Verilog-2001 for HLS.

This is not the full Wren language. It does not include the official Wren VM,
a garbage collector, dynamic values, fibers or modules. Those are provided by
the separate [hosted Wren baseline](wren-hosted.md) (`--lang=wrenvm`) and
[native dynamic slice](wren-native.md) (`--lang=wren-native`), while MicroWren
is the static, synthesizable profile. A program outside the subset is
rejected with a line/column diagnostic instead of being silently translated with
different semantics.

## Quick start

```sh
make
./cfabric examples/micro/wren/sum_sq.wren
# 385
```

Use the extension or the explicit language name:

```sh
./cfabric --lang=wren program.wren
```

The same example synthesizes:

```sh
./cfabric --verilog --tb -o sum_sq.v examples/micro/wren/sum_sq.wren
```

## Accepted language

```wren
class Accumulator {
  construct new() { _sum = 0 }
  add(x) { _sum = _sum + x }
  value { _sum }
}

var acc = Accumulator.new()
for (i in 1..10) acc.add(i * i)
System.print(acc.value) // 385
```

Supported constructs:

- Top-level statements, which become `main`.
- `var` declarations with initializers, assignment, compound assignment,
  arithmetic, comparison, logical, bitwise and ternary operators.
- `if`/`else`, `while`, inclusive `for (i in a..b)` ranges (and exclusive
  `a...b`), `break`, `continue` and `return`.
- Classes with:
  - scalar instance fields written `_name`;
  - constructors `construct new(...)`;
  - instance methods, getters and `static` methods/getters;
  - constructor/method selection by name and arity;
  - implicit `this` in instance methods and constructors.
- `System.print` and `System.write` for integers, doubles, booleans and strings.
- String escapes, line comments, nested block comments, decimal/hex integers
  and floating-point literals.
- Integer-valued `for` bounds are evaluated once per loop, as in Wren.

## MicroWren semantics

MicroWren is statically resolved. Parameters, locals, fields and method/static
getter results have their types inferred from literals, operations and call
sites, with integer evidence allowed to widen to double. No runtime type tags
or garbage-collected objects exist.

Important differences from the Wren VM:

| Topic | MicroWren v1 |
| :--- | :--- |
| Number type | Integer-only expressions use `int64_t`; a decimal literal or a mix with one promotes to `double`. Integer division truncates. |
| Objects | Class values are C structs with **value semantics**. `var b = a` copies `a`; passing an object to a method passes a copy. There is no object identity or aliasing. |
| Fields | Fields are scalar and zero-initialized. Reading an unassigned field yields zero, not `null`. Class-valued fields are rejected. |
| Null | `null` is not accepted in v1. Methods that return a value must return on every path. |
| Setters | Not supported; expose mutation through a method (`obj.set(x)`). |
| Field visibility | `_field` is only usable inside its class; external access goes through getters/methods. |
| Temporary objects | Methods/getters are called on named values (`var p = Point.new(...)` then `p.x`), not on a constructor result chain such as `Point.new(...).x`. This keeps the generated C portable and synthesizable. |
| Strings | String literals, assignment, printing and value equality are supported. Interpolation (`%(...)`) and `+` concatenation are rejected. |
| Collections | List literals, list indexing and maps are not implemented. |
| Functions | No free functions, closures or `Fn` values. Reusable code lives in methods. |
| Objects and operators | Operator methods, `is` tests, inheritance and `super` are rejected. |
| Modules | `import`, foreign classes/methods are rejected; a compilation unit is self-contained. |
| Booleans | `System.print(true)` prints `true`/`false`; logical operators require `Bool`. |

The value-semantics choice is deliberate for the first profile: it needs no
heap, keeps C structs trivially synthesizable and makes GC out of scope. It is
the main reason MicroWren is a *micro* language rather than a drop-in Wren
implementation. A hosted Wren profile with heap objects and a VM/runtime is a
separate tier.

## Synthesizable subset

`--verilog --tb` works for closed-world integer/bool programs whose classes
and methods are statically resolved. The checked-in class accumulator kernel
emits Verilog, passes Verilator lint and simulates with `PRINTF=385`;
see `tests/frontends/micro/test_micro_wren.py` and
`tests/frontends/micro/test_micro_conformance.py`.

In practice the HLS-safe subset is:

- `int64_t` arithmetic and comparisons (integer-only expressions);
- `Bool`, control flow and integer `for` ranges;
- scalar fields, constructors, methods, getters and static methods;
- `System.print`/`System.write` of integers.

Strings, doubles and any construct that the C pipeline
cannot synthesize are outside the HLS subset; the normal HLS diagnostics apply.

## Type and return rules

- Every `var` needs an initializer. Top-level and local variables are scoped to
  their block; shadowing an outer local in a nested block is allowed, duplicate
  names in one scope are not.
- A method parameter must acquire a type from an operation in the body or from
  calls. An uncalled method with a never-used parameter is a compile error.
- A method with no value-returning `return` is `void`. A value-returning method
  must return on every control-flow path; falling off the end is not treated as
  returning `null`.
- Constructors cannot return a value. A getter is written as `name { expr }` and
  must produce a value.
- Methods are overloaded by name and arity, but not by parameter type.

## Implementation

The frontend lives in `src/micro/`:

| File | Role |
| :--- | :--- |
| `micro_wren.c` | Entry point and arena lifetime; includes the implementation fragments. |
| `wren_internal.h` | Internal AST, type, lexer, parser and codegen data structures. |
| `wren_lexer.inc` | Tokens, literals, strings, nested comments, source locations. |
| `wren_parser.inc` | Recursive-descent declarations and Pratt-style expressions. |
| `wren_sema.inc` | Closed-world class/method tables, field collection, monotone type inference, return checks, HLS-friendly lowering rules. |
| `wren_codegen.inc` | C99 emission through `MicroBuf`: structs, mangled methods, prototypes, explicit constructors and scalar control flow. |

Generated wrappers are prefixed with `cfw_` / `cfw_f_` / `cfw_v` to avoid C
keyword and library collisions. Generated code includes a small inline string
comparison helper instead of calling `strcmp`, so unused string support does not
introduce an external symbol into HLS programs.

For debugging, `CF_WREN_DUMP_C=1 ./cfabric program.wren` writes the generated C
to stderr before the C frontend compiles it.

## Tests

```sh
make test-wren
python3 tests/frontends/micro/test_micro_wren.py
python3 tests/frontends/micro/test_micro_samples.py
python3 tests/frontends/micro/test_micro_conformance.py
```

`test_micro_wren.py` covers positive execution, 26 source diagnostics, language
selection and native+HLS output for the class example. The sample and
conformance suites include Wren beside the other micro-languages.
