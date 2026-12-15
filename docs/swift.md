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
- payload-free `enum Color { case red, green, blue }`; values are sequential
  and `Color.red` / `.red` produce enum-typed scalars.
- optionals: `Int?` (and enum optional) types, `nil`, `if let x = ... { ... }
  else { ... }` / `if var`, postfix `!` force-unwrap, `x ?? fallback`,
  `== nil`/`!= nil`, optional function parameters and returns. An optional is
  one scalar wire with `INT64_MIN` as the nil sentinel, so `Int.min` is reserved
  and force-unwrapping nil does not trap.
- flattened value-semantics structs: `struct Point { var x: Int; var y: Int }`,
  memberwise initializer `Point(x: 1, y: 2)` (labels or positional),
  field read and field assignment (`p.x = 5`), whole-struct copy/assignment,
  passing a struct by value to a function (fields flatten into parameters) and
  returning a struct by value. Struct returns use a transient global return
  buffer: the callee stores its flattened fields and returns the buffer address,
  and the caller immediately loads them into SSA wires, so nested/recursive
  calls are safe in the single-threaded hardware model. Struct fields may be
  `Int`, enum or optional scalars. Not yet in S2: nested struct fields,
  optional structs, struct printing, tuples and mutual recursion.

## RTL lowering

Non-recursive functions reach `--verilog` as ordinary cores; `sq(7)` synthesizes
`main` and `sq` with no `cfrt_*` module and Verilator prints `PRINTF=49`
(`RESULT=0`, because the script entry returns 0). Recursive functions also
reach RTL now: the Verilog backend detects self-recursive `OP_CORE_CALL`, emits
a synchronous single-port `rec_mem` call stack (32 frames), saves all flop
slots, live cross-block wires and a return call id per frame, and dispatches
back to the call continuation on return. `fact(10)` and two-call `fib(8)` match
native in Verilator. Mutual recursion is not accepted by the single-pass S1/S2
function table (a function must be declared before it is called); self
recursion and tail/loop recursion work.

Not in the subset: arrays, strings, protocols, generics, closures,
`&&`/`||` (diagnosed), ARC, tuples, throwing/async functions, and the full
Swift standard library. Division by zero is the hardware semantics, unlike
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

S2 extras: nested/optional structs, tuples, mutual recursion, then S4/S5
(classes/protocols and actors) on the Phase G runtime.
