# The Swift frontend (S1)

`src/frontend/swift/swift.c` lowers a minimal Swift subset directly to CFabric
IR: no generated C and no VM. Each `func` becomes a CFabric core, each parameter
or local is a flop slot, `if`/`while` become labels and branches, and calls are
ordinary `OP_CORE_CALL` / `OP_ARG` nodes. `Int` is 64-bit like `swiftc`, so the
checksums compare directly.

```sh
cfabric bench/swift/fib.swift        # 832040
cfabric --lang=swift -e 'var i = 0; var s = 0; while i < 10 { s = s + i; i = i + 1 }; print(s)'
```

## Subset

- top-level `func name(_ a: Int, ...) -> Int { ... }` (or unlabeled `a: Int`)
- `let` / `var` with reassignment, `if`/`else` (and `else if`), `while`, `return`
- integer literals, `+ - * / %`, comparisons, unary `-`/`!`, parentheses
- top-level statements, `print(expr)` (prints with `%lld`)
- recursive calls (on the host stack)

Non-recursive functions also reach `--verilog`: `sq(7)` synthesizes `main` and
`sq` with no `cfrt_*` module and Verilator prints `PRINTF=49` (`RESULT=0`,
because the script entry returns 0). Recursive functions on RTL wait for the
explicit stack work, the same as Lisp.

Not in S1: structs, enums, optionals, arrays, strings, protocols, generics,
closures, `&&`/`||` (diagnosed), ARC, and RTL lowering of recursive calls.
Division by zero is the hardware semantics, unlike Swift's trap; the benchmark
kernels keep divisors nonzero.

## Verification

`bench/swift/{fact,fib,gcd,sumsq,primes}.swift` are the same five kernels as the
Lisp, Scheme and C suites; `tools/oracle.py` runs `swiftc -O` and the direct IR
lowering side by side and requires identical checksums.
`tests/frontends/swift/test_swift.py` (`make test-swift`) keeps the frontend
covered without swiftc. The frontend is enabled in the Makefile build with
`FRONTENDS` containing `swift` (`CF_FRONTEND_SWIFT`); the embeddable meson build
sets it to 0.

## Next

S2: structs, enums, optionals, `switch`, tuples. S4/S5 (classes/protocols and
actors) wait on the Phase G runtime and are separate milestones.
