# The Swift frontend (S1 + S2)

`src/frontend/swift/swift.c` lowers a Swift subset directly to CFabric IR: no
generated C and no VM. Each `func` becomes a CFabric core, each parameter or
local is a flop slot (a struct occupies one slot per flattened field),
`if`/`while`/`switch` become labels and branches, and calls are ordinary
`OP_CORE_CALL` / `OP_ARG` nodes. `Int` is 64-bit like `swiftc`, so checksums
compare directly.

```sh
cfabric bench/swift/fib.swift        # 832040
cfabric --lang=swift -e 'var i = 0; var s = 0; while i < 10 { s = s + i; i = i + 1 }; print(s)'
cfabric --verilog --tb --lang=swift -e 'func fact(_ n: Int) -> Int { if n < 2 { return 1 }; return n * fact(n - 1) }; print(fact(10))'
```

## Subset

S1 (the five benchmark kernels use only this):

- top-level `func name(_ a: Int, ...) -> Int { ... }` (or unlabeled `a: Int`)
- `let` / `var` with reassignment, `if`/`else` (and `else if`), `while`, `return`
- integer literals, `+ - * / %`, comparisons, unary `-`/`!`, parentheses
- top-level statements, `print(expr)` (prints with `%lld`)
- recursive calls

S2 additions:

- `switch` on `Int` or a payload-free enum: `case 0:`, `case 1, 2:`,
  `case -1:`, `case .red:`, `default:` (must be last), `break` (also breaks
  `while`). There is no implicit fallthrough.
- `enum`: payload-free cases (`enum Color { case red, green, blue }`, values
  sequential, `Color.red` / `.red` produce enum-typed scalars) and payload
  cases (`enum Shape { case none; case circle(Int); case rect(Int, Int) }`).
  Construct with `Shape.circle(4)` or `.circle(4)`; switch patterns bind the
  payload with `case .circle(let r):` or `case let .rect(w, h):` (positional or
  labeled fields). A payload enum is laid out as a tag wire plus the largest
  case payload, so the discriminant and payload cross calls/returns/fields like
  any other flattened aggregate.
- optionals: `Int?`, enum/struct optionals, `nil`, `if let x = ... { ... }
  else { ... }` / `if var`, postfix `!` force-unwrap, `x ?? fallback`,
  `== nil`/`!= nil` and optional equality, optional function parameters and
  returns. An optional is a tag wire plus the flattened payload wires, so
  `Int.min` is a normal value; force-unwrapping nil does not trap.
- flattened value-semantics structs: `struct Point { var x: Int; var y: Int }`,
  memberwise initializer `Point(x: 1, y: 2)` (labels or positional),
  field read and nested field assignment (`p.x = 5`, `r.a.x = 7`),
  whole-struct copy/assignment, passing a struct by value to a function,
  returning a struct by value (and fields may themselves be nested structs,
  enums or optionals). Any aggregate whose flattened shape has more than one
  wire is returned through a transient global return buffer: the callee stores
  its wires and returns the buffer address, and the caller immediately loads
  them into SSA wires.
- tuples: `(Int, Int)` types, `(a, b)` literals, `.0`/`.1` field access and
  assignment, tuple parameters and returns, and declaration destructuring
  (`let (a, b) = ...`, nested patterns, `_` wildcards). Tuple assignment to
  existing variables is not yet supported.
- function signatures are collected before bodies, so a function can be
  called before its definition and mutually recursive functions work natively
  (for example `even`/`odd`). Self-recursive functions also work on RTL; mutual
  recursion on RTL is refused with a diagnostic rather than emitting cyclic
  module instantiations.

Struct/tuple/optional flattening is capped at 16 fields / 32 wires, and
non-scalar printing is not in the subset (print an element or unwrap first).

## RTL lowering

Non-recursive functions reach `--verilog` as ordinary cores; `sq(7)` synthesizes
`main` and `sq` with no `cfrt_*` module and Verilator prints `PRINTF=49`
(`RESULT=0`, because the script entry returns 0). Recursive functions also
reach RTL now: the Verilog backend detects self-recursive `OP_CORE_CALL`, emits
a synchronous single-port `rec_mem` call stack (32 frames), saves all flop
slots, live cross-block wires and a return call id per frame, and dispatches
back to the call continuation on return. `fact(10)` and two-call `fib(8)` match
native in Verilator. Mutual recursion works natively but is diagnosed on RTL (the
backend instantiates a module per function and will not create a cyclic module
graph); self recursion and tail/loop recursion work on RTL.

Not in the subset: arrays, strings, protocols, generics, closures,
`&&`/`||` (diagnosed), ARC, tuple assignment destructuring, non-scalar
`print` (print an element or unwrap first), throwing/async functions, and the
full Swift standard library. Division by zero is the hardware semantics, unlike
Swift's trap; the benchmark kernels keep divisors nonzero.

## Verification

`bench/swift/{fact,fib,gcd,sumsq,primes}.swift` are the same five kernels as the
Lisp, Scheme and C suites; `tools/oracle.py` runs `swiftc -O` and the direct IR
lowering side by side and requires identical checksums.
`tests/frontends/swift/test_swift.py` (`make test-swift`) covers S1, the S2
cases (compared against `swiftc -O` when it is installed), and Verilator runs
of non-recursive and recursive RTL. The frontend is enabled in the Makefile
build with `FRONTENDS` containing `swift` (`CF_FRONTEND_SWIFT`); the embeddable
meson build sets it to 0.

## Next

Next: SCC-based RTL lowering for mutual recursion, non-scalar printing and
tuple assignment destructuring, then S4/S5 (classes/protocols and actors) on
the Phase G runtime.
